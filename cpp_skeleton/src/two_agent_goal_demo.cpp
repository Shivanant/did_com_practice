#include "two_agent_goal_demo.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "agent_ffi.h"

namespace {

constexpr const char kMediatorServiceEndpoint[] = "https://mediator.ajna.dev";
constexpr const char kMediatorOOBUrl[] =
    "https://mediator.ajna.dev/invite?oob="
    "eyJAdHlwZSI6Imh0dHBzOi8vZGlkY29tbS5vcmcvb3V0LW9mLWJhbmQvMS4xL2ludml0YXRpb24i"
    "LCJAaWQiOiIxOTc3NmQ2OC1jNjE4LTQxNjQtYmFkYi05YzIxOTAwNzIxYTgiLCJsYWJlbCI6Ik1l"
    "ZGlhdG9yIiwiYWNjZXB0IjpbImRpZGNvbW0vYWlwMSIsImRpZGNvbW0vYWlwMjtlbnY9cmZjMTki"
    "XSwiaGFuZHNoYWtlX3Byb3RvY29scyI6WyJodHRwczovL2RpZGNvbW0ub3JnL2RpZGV4Y2hhbmdl"
    "LzEuMSIsImh0dHBzOi8vZGlkY29tbS5vcmcvY29ubmVjdGlvbnMvMS4wIl0sInNlcnZpY2VzIjpb"
    "eyJpZCI6IiNpbmxpbmUtMCIsInNlcnZpY2VFbmRwb2ludCI6Imh0dHBzOi8vbWVkaWF0b3IuYWpu"
    "YS5kZXYiLCJ0eXBlIjoiZGlkLWNvbW11bmljYXRpb24iLCJyZWNpcGllbnRLZXlzIjpbImRpZDpr"
    "ZXk6ejZNa2ZrZHRDVnlzdmRpRXNFcEtkbmh3YjdGam9QQmpjNjdNVGVSM2JRQ3A2OHRTIl0sInJv"
    "dXRpbmdLZXlzIjpbXX0seyJpZCI6IiNpbmxpbmUtMSIsInNlcnZpY2VFbmRwb2ludCI6Indzczov"
    "L21lZGlhdG9yLmFqbmEuZGV2IiwidHlwZSI6ImRpZC1jb21tdW5pY2F0aW9uIiwicmVjaXBpZW50"
    "S2V5cyI6WyJkaWQ6a2V5Ono2TWtma2R0Q1Z5c3ZkaUVzRXBLZG5od2I3RmpvUEJqYzY3TVRlUjNi"
    "UUNwNjh0UyJdLCJyb3V0aW5nS2V5cyI6W119XX0";

constexpr const char kGoalCode[] = "chat-connect";
constexpr const char kGoal[] = "Establish a DIDComm chat channel";

std::string CopyAndFreeRustString(char* value) {
  if (value == nullptr) {
    return {};
  }
  std::string out(value);
  agent_string_free(value);
  return out;
}

std::string GetLastFfiError() {
  const char* err = agent_get_last_error();
  if (err == nullptr) {
    return "<no error message>";
  }
  std::string out(err);
  agent_string_free(const_cast<char*>(err));
  return out;
}

bool CheckOk(AgentErrorCode code, const char* step) {
  if (code == AgentErrorCode_Success) {
    return true;
  }
  std::cerr << "[ERROR] " << step << " failed. code=" << static_cast<int>(code)
            << ", detail=" << GetLastFfiError() << "\n";
  return false;
}

void FreeRustStringIfSet(char*& ptr) {
  if (ptr) {
    agent_string_free(ptr);
    ptr = nullptr;
  }
}

extern "C" void OnAgentEvent(const char* event_type,
                             const char* event_json,
                             void* user_data) {
  const char* agent_name = user_data ? static_cast<const char*>(user_data) : "?";
  std::string type = event_type ? event_type : "";
  std::string json = event_json ? event_json : "{}";

  std::cout << "[EVENT][" << agent_name << "] " << type << " -> " << json << "\n";

  // Event strings are Rust-owned and must be freed by caller.
  if (event_type) {
    agent_string_free(const_cast<char*>(event_type));
  }
  if (event_json) {
    agent_string_free(const_cast<char*>(event_json));
  }
}

#if defined(_WIN32)
HMODULE GetAgentFfiModule() {
  static HMODULE module = []() -> HMODULE {
    HMODULE handle = ::GetModuleHandleW(L"agent_ffi.dll");
    if (!handle) {
      handle = ::LoadLibraryW(L"agent_ffi.dll");
    }
    return handle;
  }();
  return module;
}

template <typename Fn>
Fn ResolveAgentFfiSymbol(const char* symbol) {
  HMODULE module = GetAgentFfiModule();
  if (!module) {
    return nullptr;
  }
  return reinterpret_cast<Fn>(::GetProcAddress(module, symbol));
}
#endif

using CreateInvitationWithGoalFn =
    AgentErrorCode (*)(AgentOpaque* agent,
                       const char* label,
                       const char* goal_code,
                       const char* goal,
                       char** out_oob_id,
                       char** out_invitation_url);

using AcceptInvitationWithGoalFn =
    AgentErrorCode (*)(AgentOpaque* agent,
                       const char* invitation_url,
                       const char* expected_goal_code,
                       const char* expected_goal,
                       char** out_connection_id);

CreateInvitationWithGoalFn GetCreateInvitationWithGoalFn() {
#if defined(_WIN32)
  static CreateInvitationWithGoalFn fn = []() -> CreateInvitationWithGoalFn {
    auto* direct =
        ResolveAgentFfiSymbol<CreateInvitationWithGoalFn>("agent_create_invitation_with_goal");
    if (direct) {
      return direct;
    }
    return ResolveAgentFfiSymbol<CreateInvitationWithGoalFn>(
        "agent_create_invitaion_with_goal");
  }();
  return fn;
#else
  return nullptr;
#endif
}

AcceptInvitationWithGoalFn GetAcceptInvitationWithGoalFn() {
#if defined(_WIN32)
  static AcceptInvitationWithGoalFn fn =
      ResolveAgentFfiSymbol<AcceptInvitationWithGoalFn>(
          "agent_accept_invitation_with_goal");
  return fn;
#else
  return nullptr;
#endif
}

bool CreateInvitationWithGoal(AgentOpaque* agent,
                              const char* label,
                              const char* goal_code,
                              const char* goal,
                              char** out_oob_id,
                              char** out_invitation_url) {
  auto* fn = GetCreateInvitationWithGoalFn();
  if (!fn) {
    std::cerr << "[ERROR] Goal create API not found in loaded agent_ffi.dll. "
              << "Rebuild/copy the latest DLL with goal support.\n";
    return false;
  }
  return CheckOk(fn(agent, label, goal_code, goal, out_oob_id, out_invitation_url),
                 "agent_create_invitation_with_goal");
}

bool AcceptInvitationWithGoal(AgentOpaque* agent,
                              const char* invitation_url,
                              const char* expected_goal_code,
                              const char* expected_goal,
                              char** out_connection_id) {
  auto* fn = GetAcceptInvitationWithGoalFn();
  if (!fn) {
    std::cerr << "[ERROR] Goal accept API not found in loaded agent_ffi.dll. "
              << "Rebuild/copy the latest DLL with goal support.\n";
    return false;
  }
  return CheckOk(fn(agent, invitation_url, expected_goal_code, expected_goal,
                    out_connection_id),
                 "agent_accept_invitation_with_goal");
}

bool ConfigureAgent(AgentConfigOpaque* config,
                    const char* label,
                    const char* wallet_key,
                    const char* sqlite_url) {
  return CheckOk(agent_config_set_label(config, label), "agent_config_set_label") &&
         CheckOk(agent_config_set_wallet_key(config, wallet_key),
                 "agent_config_set_wallet_key") &&
         CheckOk(agent_config_set_storage_path(config, sqlite_url),
                 "agent_config_set_storage_path") &&
         CheckOk(agent_config_set_auto_accept_connections(config, 1),
                 "agent_config_set_auto_accept_connections") &&
         CheckOk(agent_config_set_auto_create_did(config, 1),
                 "agent_config_set_auto_create_did") &&
         CheckOk(agent_config_set_invitation_url_base(config, kMediatorServiceEndpoint),
                 "agent_config_set_invitation_url_base") &&
         CheckOk(agent_config_add_endpoint(config, kMediatorServiceEndpoint),
                 "agent_config_add_endpoint") &&
         CheckOk(agent_config_enable_mediation_recipient(config),
                 "agent_config_enable_mediation_recipient") &&
         CheckOk(agent_config_set_mediator_url(config, kMediatorOOBUrl),
                 "agent_config_set_mediator_url");
}

bool BuildAndInitializeAgent(const char* agent_name,
                             const char* label,
                             const char* wallet_key,
                             const char* sqlite_url,
                             AgentOpaque** out_agent) {
  AgentConfigOpaque* config = agent_config_new();
  if (config == nullptr) {
    std::cerr << "[ERROR] agent_config_new returned nullptr for " << agent_name
              << "\n";
    return false;
  }

  if (!ConfigureAgent(config, label, wallet_key, sqlite_url)) {
    agent_config_free(config);
    return false;
  }

  AgentOpaque* agent = nullptr;
  if (!CheckOk(agent_build(config, &agent), "agent_build")) {
    agent_config_free(config);
    return false;
  }
  // agent_build consumes config on success.
  config = nullptr;

  if (agent == nullptr) {
    std::cerr << "[ERROR] agent_build succeeded but returned null pointer for "
              << agent_name << "\n";
    return false;
  }

  if (!CheckOk(agent_set_event_callback(agent, OnAgentEvent,
                                        const_cast<char*>(agent_name)),
               "agent_set_event_callback")) {
    agent_free(agent);
    return false;
  }

  std::cout << "[START][" << agent_name << "] agent initialization\n";
  if (!CheckOk(agent_initialize(agent), "agent_initialize")) {
    agent_free(agent);
    return false;
  }
  std::cout << "[OK][" << agent_name << "] initialized\n";

  *out_agent = agent;
  return true;
}

void PrintConnections(const char* agent_name, AgentOpaque* agent) {
  char* connections_json = nullptr;
  if (CheckOk(agent_get_all_connections(agent, &connections_json),
              "agent_get_all_connections")) {
    std::cout << "[INFO][" << agent_name << "] connections="
              << CopyAndFreeRustString(connections_json) << "\n";
  }
}

void PrintInvitationOnAccepterSide(AgentOpaque* accepter,
                                   const std::string& invitation_url) {
  std::cout << "[B] Invitation received from A:\n" << invitation_url << "\n";
  char* parsed_services_json = nullptr;
  if (CheckOk(agent_parse_invitation_services(accepter, invitation_url.c_str(),
                                              &parsed_services_json),
              "agent_parse_invitation_services")) {
    std::cout << "[B] Parsed invitation services="
              << CopyAndFreeRustString(parsed_services_json) << "\n";
  } else {
    FreeRustStringIfSet(parsed_services_json);
  }
}

}  // namespace

int RunTwoAgentGoalDemo() {
  std::cout << "=== agent_ffi C++ two-agent goal demo ===\n";

  if (!CheckOk(agent_ffi_init(), "agent_ffi_init")) {
    return 1;
  }

  AgentOpaque* agent_a = nullptr;
  AgentOpaque* agent_b = nullptr;
  char* oob_id = nullptr;
  char* invitation_url = nullptr;
  char* b_connection_id = nullptr;

  int exit_code = 1;

  if (!BuildAndInitializeAgent("A", "Agent A", "dev-wallet-key-agent-a",
                               "sqlite://./agent_a.db", &agent_a) ||
      !BuildAndInitializeAgent("B", "Agent B", "dev-wallet-key-agent-b",
                               "sqlite://./agent_b.db", &agent_b)) {
    goto cleanup;
  }

  PrintConnections("A", agent_a);
  PrintConnections("B", agent_b);

  if (!CreateInvitationWithGoal(agent_a, "Agent A Goal Invite", kGoalCode, kGoal,
                                &oob_id, &invitation_url)) {
    goto cleanup;
  }

  {
    std::string oob_id_str = CopyAndFreeRustString(oob_id);
    std::string invitation_url_str = CopyAndFreeRustString(invitation_url);
    oob_id = nullptr;
    invitation_url = nullptr;

    std::cout << "[OK][A] Goal OOB id: " << oob_id_str << "\n";
    std::cout << "[OK][A] Goal Invitation URL:\n" << invitation_url_str << "\n";

    // Print invitation details from accepter-side context before acceptance.
    PrintInvitationOnAccepterSide(agent_b, invitation_url_str);

    if (!AcceptInvitationWithGoal(agent_b, invitation_url_str.c_str(), kGoalCode, kGoal,
                                  &b_connection_id)) {
      goto cleanup;
    }

    std::cout << "[OK][B] accepted goal invitation, connection id="
              << CopyAndFreeRustString(b_connection_id) << "\n";
    b_connection_id = nullptr;
  }

  // Give async state updates a moment, then print both views.
  std::this_thread::sleep_for(std::chrono::seconds(2));
  PrintConnections("A", agent_a);
  PrintConnections("B", agent_b);

  exit_code = 0;

cleanup:
  FreeRustStringIfSet(oob_id);
  FreeRustStringIfSet(invitation_url);
  FreeRustStringIfSet(b_connection_id);
  if (agent_a) {
    agent_free(agent_a);
  }
  if (agent_b) {
    agent_free(agent_b);
  }
  agent_ffi_shutdown();

  std::cout << "=== done ===\n";
  return exit_code;
}
