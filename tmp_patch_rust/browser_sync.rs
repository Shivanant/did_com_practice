//! Browser Sync FFI functions
//!
//! C-compatible API for P2P browser data synchronization over DIDComm.

use std::ffi::{CStr, CString, c_char};
use crate::error::{AgentErrorCode, set_last_error};
use crate::types::AgentOpaque;
use crate::runtime::block_on;

/// Initialize the browser sync module.
///
/// Must be called after agent initialization to register DIDComm handlers.
///
/// # Safety
/// Agent pointer must be valid.
#[no_mangle]
pub extern "C" fn agent_browser_sync_init(
    agent: *mut AgentOpaque,
) -> AgentErrorCode {
    if agent.is_null() {
        set_last_error("Agent is null");
        return AgentErrorCode::NullPointer;
    }

    let agent_ref = unsafe { &*agent };
    let agent_arc = &agent_ref.agent;

    // Use same unsafe pattern as lifecycle.rs for mutable access
    let agent_ptr = std::sync::Arc::as_ptr(agent_arc) as *mut agent::Agent;
    let result = block_on(async {
        let agent_mut = unsafe { &mut *agent_ptr };
        agent_mut.setup_browser_sync().await
            .map_err(|e| format!("Failed to init browser sync: {}", e))
    });

    match result {
        Ok(_) => AgentErrorCode::Success,
        Err(e) => {
            set_last_error(&e);
            AgentErrorCode::Runtime
        }
    }
}

/// Mark a connection as a sync partner.
///
/// # Arguments
/// * `agent` - Agent handle
/// * `connection_id` - DIDComm connection ID
/// * `device_name` - Human-readable device name
/// * `device_type` - Device type ("desktop", "android", "ios")
/// * `sync_types_json` - JSON array of data types, e.g. `["Bookmarks","History"]`
/// * `out_json` - Output: partner record as JSON
///
/// # Safety
/// All pointers must be valid. Output string must be freed with `agent_string_free()`.
#[no_mangle]
pub extern "C" fn agent_sync_mark_partner(
    agent: *mut AgentOpaque,
    connection_id: *const c_char,
    device_name: *const c_char,
    device_type: *const c_char,
    sync_types_json: *const c_char,
    out_json: *mut *mut c_char,
) -> AgentErrorCode {
    if agent.is_null() || connection_id.is_null() || device_name.is_null()
        || device_type.is_null() || sync_types_json.is_null() || out_json.is_null()
    {
        set_last_error("Required pointer is null");
        return AgentErrorCode::NullPointer;
    }

    let connection_id = match unsafe { CStr::from_ptr(connection_id).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8 connection_id: {}", e)); return AgentErrorCode::InvalidArgument; }
    };
    let device_name = match unsafe { CStr::from_ptr(device_name).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8 device_name: {}", e)); return AgentErrorCode::InvalidArgument; }
    };
    let device_type = match unsafe { CStr::from_ptr(device_type).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8 device_type: {}", e)); return AgentErrorCode::InvalidArgument; }
    };
    let sync_types_str = match unsafe { CStr::from_ptr(sync_types_json).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8 sync_types: {}", e)); return AgentErrorCode::InvalidArgument; }
    };

    let agent_ref = unsafe { &*agent };
    let agent_clone = agent_ref.agent.clone();

    let result = block_on(async move {
        let sync_types: Vec<protocol_browser_sync::SyncDataType> =
            serde_json::from_str(&sync_types_str)
                .map_err(|e| format!("Invalid sync_types JSON: {}", e))?;

        let bs = agent_clone.browser_sync.as_ref()
            .ok_or_else(|| "Browser sync not initialized".to_string())?;

        let record = bs.add_partner(&connection_id, &device_name, &device_type, sync_types)
            .await
            .map_err(|e| format!("Failed to add partner: {}", e))?;

        serde_json::to_string(&record)
            .map_err(|e| format!("Serialization error: {}", e))
    });

    match result {
        Ok(json) => {
            match CString::new(json) {
                Ok(c_str) => { unsafe { *out_json = c_str.into_raw() }; AgentErrorCode::Success }
                Err(_) => { set_last_error("JSON contains null bytes"); AgentErrorCode::Serialization }
            }
        }
        Err(e) => { set_last_error(&e); AgentErrorCode::Runtime }
    }
}

/// Remove a sync partner.
///
/// # Safety
/// All pointers must be valid.
#[no_mangle]
pub extern "C" fn agent_sync_remove_partner(
    agent: *mut AgentOpaque,
    connection_id: *const c_char,
) -> AgentErrorCode {
    if agent.is_null() || connection_id.is_null() {
        set_last_error("Required pointer is null");
        return AgentErrorCode::NullPointer;
    }

    let connection_id = match unsafe { CStr::from_ptr(connection_id).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };

    let agent_ref = unsafe { &*agent };
    let agent_clone = agent_ref.agent.clone();

    let result = block_on(async move {
        let bs = agent_clone.browser_sync.as_ref()
            .ok_or_else(|| "Browser sync not initialized".to_string())?;
        bs.remove_partner(&connection_id).await
            .map_err(|e| format!("Failed to remove partner: {}", e))
    });

    match result {
        Ok(_) => AgentErrorCode::Success,
        Err(e) => { set_last_error(&e); AgentErrorCode::Runtime }
    }
}

/// Get all sync partners as JSON.
///
/// # Safety
/// All pointers must be valid. Output string must be freed with `agent_string_free()`.
#[no_mangle]
pub extern "C" fn agent_sync_get_partners(
    agent: *mut AgentOpaque,
    out_json: *mut *mut c_char,
) -> AgentErrorCode {
    if agent.is_null() || out_json.is_null() {
        set_last_error("Required pointer is null");
        return AgentErrorCode::NullPointer;
    }

    let agent_ref = unsafe { &*agent };
    let agent_clone = agent_ref.agent.clone();

    let result = block_on(async move {
        let bs = agent_clone.browser_sync.as_ref()
            .ok_or_else(|| "Browser sync not initialized".to_string())?;
        let partners = bs.get_partners().await
            .map_err(|e| format!("Failed to get partners: {}", e))?;
        serde_json::to_string(&partners)
            .map_err(|e| format!("Serialization error: {}", e))
    });

    match result {
        Ok(json) => {
            match CString::new(json) {
                Ok(c_str) => { unsafe { *out_json = c_str.into_raw() }; AgentErrorCode::Success }
                Err(_) => { set_last_error("JSON contains null bytes"); AgentErrorCode::Serialization }
            }
        }
        Err(e) => { set_last_error(&e); AgentErrorCode::Runtime }
    }
}

/// Push sync changes to a specific partner.
///
/// # Arguments
/// * `changes_json` - JSON array of ChangeEntry objects
/// * `out_json` - Output: SyncPushMessage as JSON that was sent via DIDComm
///
/// # Safety
/// All pointers must be valid. Output string must be freed with `agent_string_free()`.
#[no_mangle]
pub extern "C" fn agent_sync_push_changes(
    agent: *mut AgentOpaque,
    connection_id: *const c_char,
    changes_json: *const c_char,
    out_json: *mut *mut c_char,
) -> AgentErrorCode {
    if agent.is_null() || connection_id.is_null() || changes_json.is_null() || out_json.is_null() {
        set_last_error("Required pointer is null");
        return AgentErrorCode::NullPointer;
    }

    let connection_id = match unsafe { CStr::from_ptr(connection_id).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };
    let changes_str = match unsafe { CStr::from_ptr(changes_json).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };

    let agent_ref = unsafe { &*agent };
    let agent_clone = agent_ref.agent.clone();

    let result = block_on(async move {
        let changes: Vec<protocol_browser_sync::ChangeEntry> =
            serde_json::from_str(&changes_str)
                .map_err(|e| format!("Invalid changes JSON: {}", e))?;

        let bs = agent_clone.browser_sync.as_ref()
            .ok_or_else(|| "Browser sync not initialized".to_string())?;

        let push_msg = bs.create_push_message(&connection_id, changes).await
            .map_err(|e| format!("Failed to create push: {}", e))?;

        let body = serde_json::to_value(&push_msg)
            .map_err(|e| format!("Failed to serialize push: {}", e))?;

        let msg = didcomm_core::Message::builder(protocol_browser_sync::SYNC_PUSH_TYPE)
            .body(body)
            .build();

        agent_clone.send_for_connection(&connection_id, msg).await
            .map_err(|e| format!("Failed to send push: {}", e))?;

        serde_json::to_string(&push_msg)
            .map_err(|e| format!("Serialization error: {}", e))
    });

    match result {
        Ok(json) => {
            match CString::new(json) {
                Ok(c_str) => { unsafe { *out_json = c_str.into_raw() }; AgentErrorCode::Success }
                Err(_) => { set_last_error("JSON contains null bytes"); AgentErrorCode::Serialization }
            }
        }
        Err(e) => { set_last_error(&e); AgentErrorCode::Runtime }
    }
}

/// Request a full sync from a partner.
///
/// # Arguments
/// * `data_types_json` - JSON array of data types to sync, e.g. `["Bookmarks","History"]`
/// * `out_json` - Output: SyncRequestMessage as JSON that was sent via DIDComm
///
/// # Safety
/// All pointers must be valid. Output string must be freed with `agent_string_free()`.
#[no_mangle]
pub extern "C" fn agent_sync_request_full(
    agent: *mut AgentOpaque,
    connection_id: *const c_char,
    data_types_json: *const c_char,
    out_json: *mut *mut c_char,
) -> AgentErrorCode {
    if agent.is_null() || connection_id.is_null() || data_types_json.is_null() || out_json.is_null() {
        set_last_error("Required pointer is null");
        return AgentErrorCode::NullPointer;
    }

    let connection_id = match unsafe { CStr::from_ptr(connection_id).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };
    let types_str = match unsafe { CStr::from_ptr(data_types_json).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };

    let agent_ref = unsafe { &*agent };
    let agent_clone = agent_ref.agent.clone();

    let result = block_on(async move {
        let data_types: Vec<protocol_browser_sync::SyncDataType> =
            serde_json::from_str(&types_str)
                .map_err(|e| format!("Invalid data_types JSON: {}", e))?;

        let bs = agent_clone.browser_sync.as_ref()
            .ok_or_else(|| "Browser sync not initialized".to_string())?;

        let request = bs.service().create_full_sync_request(data_types);

        let body = serde_json::to_value(&request)
            .map_err(|e| format!("Failed to serialize request: {}", e))?;

        let msg = didcomm_core::Message::builder(protocol_browser_sync::SYNC_REQUEST_TYPE)
            .body(body)
            .build();

        agent_clone.send_for_connection(&connection_id, msg).await
            .map_err(|e| format!("Failed to send full sync request: {}", e))?;

        serde_json::to_string(&request)
            .map_err(|e| format!("Serialization error: {}", e))
    });

    match result {
        Ok(json) => {
            match CString::new(json) {
                Ok(c_str) => { unsafe { *out_json = c_str.into_raw() }; AgentErrorCode::Success }
                Err(_) => { set_last_error("JSON contains null bytes"); AgentErrorCode::Serialization }
            }
        }
        Err(e) => { set_last_error(&e); AgentErrorCode::Runtime }
    }
}

/// Get the version vector for a partner as JSON.
///
/// # Safety
/// All pointers must be valid. Output string must be freed with `agent_string_free()`.
#[no_mangle]
pub extern "C" fn agent_sync_get_version_vector(
    agent: *mut AgentOpaque,
    connection_id: *const c_char,
    out_json: *mut *mut c_char,
) -> AgentErrorCode {
    if agent.is_null() || connection_id.is_null() || out_json.is_null() {
        set_last_error("Required pointer is null");
        return AgentErrorCode::NullPointer;
    }

    let connection_id = match unsafe { CStr::from_ptr(connection_id).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };

    let agent_ref = unsafe { &*agent };
    let agent_clone = agent_ref.agent.clone();

    let result = block_on(async move {
        let bs = agent_clone.browser_sync.as_ref()
            .ok_or_else(|| "Browser sync not initialized".to_string())?;

        let partner = bs.get_partner(&connection_id).await
            .map_err(|e| format!("Failed to get partner: {}", e))?
            .ok_or_else(|| format!("Partner not found: {}", connection_id))?;

        serde_json::to_string(&partner.version_vector)
            .map_err(|e| format!("Serialization error: {}", e))
    });

    match result {
        Ok(json) => {
            match CString::new(json) {
                Ok(c_str) => { unsafe { *out_json = c_str.into_raw() }; AgentErrorCode::Success }
                Err(_) => { set_last_error("JSON contains null bytes"); AgentErrorCode::Serialization }
            }
        }
        Err(e) => { set_last_error(&e); AgentErrorCode::Runtime }
    }
}

/// Send a partner request message over a DIDComm connection.
///
/// # Arguments
/// * `connection_id` - Existing DIDComm connection to send request over
/// * `device_name` - This device's name
/// * `device_type` - This device's type ("desktop", "android", "ios")
///
/// # Safety
/// All pointers must be valid.
#[no_mangle]
pub extern "C" fn agent_sync_send_partner_request(
    agent: *mut AgentOpaque,
    connection_id: *const c_char,
    device_name: *const c_char,
    device_type: *const c_char,
) -> AgentErrorCode {
    if agent.is_null() || connection_id.is_null() || device_name.is_null() || device_type.is_null() {
        set_last_error("Required pointer is null");
        return AgentErrorCode::NullPointer;
    }

    let connection_id = match unsafe { CStr::from_ptr(connection_id).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };
    let device_name = match unsafe { CStr::from_ptr(device_name).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };
    let device_type = match unsafe { CStr::from_ptr(device_type).to_str() } {
        Ok(s) => s.to_string(),
        Err(e) => { set_last_error(&format!("Invalid UTF-8: {}", e)); return AgentErrorCode::InvalidArgument; }
    };

    let agent_ref = unsafe { &*agent };
    let agent_clone = agent_ref.agent.clone();

    let result = block_on(async move {
        let bs = agent_clone.browser_sync.as_ref()
            .ok_or_else(|| "Browser sync not initialized".to_string())?;

        let request = bs.create_partner_request(
            &device_name,
            &device_type,
            protocol_browser_sync::SyncDataType::all(),
        );

        let body = serde_json::to_value(&request)
            .map_err(|e| format!("Failed to serialize request: {}", e))?;

        let msg = didcomm_core::Message::builder(protocol_browser_sync::PARTNER_REQUEST_TYPE)
            .body(body)
            .build();

        agent_clone.send_for_connection(&connection_id, msg).await
            .map_err(|e| format!("Failed to send partner request: {}", e))
    });

    match result {
        Ok(_) => AgentErrorCode::Success,
        Err(e) => { set_last_error(&e); AgentErrorCode::Runtime }
    }
}
