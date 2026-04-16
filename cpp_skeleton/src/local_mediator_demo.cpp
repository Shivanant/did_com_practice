#include "local_mediator_demo.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#endif

#include "agent_ffi.h"

namespace {

constexpr const char kGoalCode[] = "chat-connect";
constexpr const char kGoal[] = "Establish a DIDComm chat channel";

const char* EnvOr(const char* name, const char* fallback) {
  const char* v = std::getenv(name);
  return (v && *v) ? v : fallback;
}

std::string MediatorEndpoint() {
  return EnvOr("MEDIATOR_ENDPOINT", "http://localhost:3000");
}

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

extern "C" void OnLocalAgentEvent(const char* event_type,
                                  const char* event_json,
                                  void* user_data) {
  const char* agent_name = user_data ? static_cast<const char*>(user_data) : "?";
  std::string type = event_type ? event_type : "";
  std::string json = event_json ? event_json : "{}";

  std::cout << "[EVENT][" << agent_name << "] " << type << " -> " << json << "\n";

  if (event_type) {
    agent_string_free(const_cast<char*>(event_type));
  }
  if (event_json) {
    agent_string_free(const_cast<char*>(event_json));
  }
}

#if defined(_WIN32)
// Very small HTTP GET using WinHTTP. Returns false on any error.
bool HttpGet(const std::wstring& host,
             INTERNET_PORT port,
             bool use_https,
             const std::wstring& path,
             std::string& out_body) {
  HINTERNET hSession = ::WinHttpOpen(L"agent_ffi_starter/1.0",
                                     WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
  if (!hSession) return false;

  HINTERNET hConnect = ::WinHttpConnect(hSession, host.c_str(), port, 0);
  if (!hConnect) {
    ::WinHttpCloseHandle(hSession);
    return false;
  }

  DWORD flags = use_https ? WINHTTP_FLAG_SECURE : 0;
  HINTERNET hRequest = ::WinHttpOpenRequest(hConnect, L"GET", path.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (!hRequest) {
    ::WinHttpCloseHandle(hConnect);
    ::WinHttpCloseHandle(hSession);
    return false;
  }

  bool ok = false;
  if (::WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      ::WinHttpReceiveResponse(hRequest, nullptr)) {
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    ::WinHttpQueryHeaders(hRequest,
                          WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                          WINHTTP_NO_HEADER_INDEX);
    if (status == 200) {
      out_body.clear();
      for (;;) {
        DWORD avail = 0;
        if (!::WinHttpQueryDataAvailable(hRequest, &avail)) break;
        if (avail == 0) {
          ok = true;
          break;
        }
        std::vector<char> buf(avail);
        DWORD read = 0;
        if (!::WinHttpReadData(hRequest, buf.data(), avail, &read)) break;
        out_body.append(buf.data(), read);
      }
    } else {
      std::cerr << "[ERROR] HTTP GET returned status " << status << "\n";
    }
  }

  ::WinHttpCloseHandle(hRequest);
  ::WinHttpCloseHandle(hConnect);
  ::WinHttpCloseHandle(hSession);
  return ok;
}

// Parse "http://host:port/path" or "https://host:port/path".
// Port is optional (defaults to 80/443). Path defaults to "/".
bool ParseEndpoint(const std::string& url,
                   std::wstring& out_host,
                   INTERNET_PORT& out_port,
                   bool& out_https,
                   std::wstring& out_path) {
  std::string u = url;
  std::string prefix;
  if (u.rfind("https://", 0) == 0) {
    out_https = true;
    prefix = "https://";
  } else if (u.rfind("http://", 0) == 0) {
    out_https = false;
    prefix = "http://";
  } else {
    return false;
  }
  u.erase(0, prefix.size());

  std::string host_port = u;
  std::string path = "/";
  auto slash = u.find('/');
  if (slash != std::string::npos) {
    host_port = u.substr(0, slash);
    path = u.substr(slash);
  }

  std::string host = host_port;
  INTERNET_PORT port = out_https ? INTERNET_DEFAULT_HTTPS_PORT
                                 : INTERNET_DEFAULT_HTTP_PORT;
  auto colon = host_port.find(':');
  if (colon != std::string::npos) {
    host = host_port.substr(0, colon);
    port = static_cast<INTERNET_PORT>(std::stoi(host_port.substr(colon + 1)));
  }

  out_host.assign(host.begin(), host.end());
  out_port = port;
  out_path.assign(path.begin(), path.end());
  return true;
}

// Minimal JSON extraction: find "invitationUrl":"<value>" and return <value>.
// Good enough for the well-known response shape from /invite.
bool ExtractInvitationUrl(const std::string& body, std::string& out_url) {
  static const std::string kKey = "\"invitationUrl\"";
  auto key_pos = body.find(kKey);
  if (key_pos == std::string::npos) return false;
  auto colon = body.find(':', key_pos + kKey.size());
  if (colon == std::string::npos) return false;
  auto first_quote = body.find('"', colon + 1);
  if (first_quote == std::string::npos) return false;
  // Find the matching end quote, skipping escaped ones.
  size_t i = first_quote + 1;
  std::string value;
  while (i < body.size()) {
    char c = body[i];
    if (c == '\\' && i + 1 < body.size()) {
      value.push_back(body[i + 1]);
      i += 2;
      continue;
    }
    if (c == '"') {
      out_url = value;
      return true;
    }
    value.push_back(c);
    ++i;
  }
  return false;
}
#endif  // _WIN32

bool FetchLocalInvitationUrl(const std::string& endpoint, std::string& out_url) {
#if defined(_WIN32)
  std::wstring host;
  INTERNET_PORT port = 0;
  bool https = false;
  std::wstring base_path;
  if (!ParseEndpoint(endpoint, host, port, https, base_path)) {
    std::cerr << "[ERROR] Could not parse MEDIATOR_ENDPOINT: " << endpoint << "\n";
    return false;
  }
  std::wstring invite_path = base_path;
  if (invite_path.empty() || invite_path == L"/") {
    invite_path = L"/invite";
  } else {
    if (invite_path.back() != L'/') invite_path.push_back(L'/');
    invite_path += L"invite";
  }

  std::string body;
  if (!HttpGet(host, port, https, invite_path, body)) {
    std::cerr << "[ERROR] Failed to GET /invite from " << endpoint
              << " — is the mediator server running?\n";
    return false;
  }
  if (!ExtractInvitationUrl(body, out_url)) {
    std::cerr << "[ERROR] Response did not contain \"invitationUrl\": " << body
              << "\n";
    return false;
  }
  return true;
#else
  (void)endpoint;
  (void)out_url;
  std::cerr << "[ERROR] FetchLocalInvitationUrl only implemented on Windows\n";
  return false;
#endif
}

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

#if defined(_WIN32)
HMODULE GetAgentFfiModuleLocal() {
  static HMODULE module = []() -> HMODULE {
    HMODULE handle = ::GetModuleHandleW(L"agent_ffi.dll");
    if (!handle) handle = ::LoadLibraryW(L"agent_ffi.dll");
    return handle;
  }();
  return module;
}

template <typename Fn>
Fn ResolveSymbolLocal(const char* symbol) {
  HMODULE module = GetAgentFfiModuleLocal();
  if (!module) return nullptr;
  return reinterpret_cast<Fn>(::GetProcAddress(module, symbol));
}
#endif

CreateInvitationWithGoalFn GetCreateInvitationWithGoalFnLocal() {
#if defined(_WIN32)
  static CreateInvitationWithGoalFn fn = []() -> CreateInvitationWithGoalFn {
    auto* direct = ResolveSymbolLocal<CreateInvitationWithGoalFn>(
        "agent_create_invitation_with_goal");
    if (direct) return direct;
    return ResolveSymbolLocal<CreateInvitationWithGoalFn>(
        "agent_create_invitaion_with_goal");
  }();
  return fn;
#else
  return nullptr;
#endif
}

AcceptInvitationWithGoalFn GetAcceptInvitationWithGoalFnLocal() {
#if defined(_WIN32)
  static AcceptInvitationWithGoalFn fn =
      ResolveSymbolLocal<AcceptInvitationWithGoalFn>(
          "agent_accept_invitation_with_goal");
  return fn;
#else
  return nullptr;
#endif
}

bool ConfigureLocalAgent(AgentConfigOpaque* config,
                         const char* label,
                         const char* wallet_key,
                         const char* sqlite_url,
                         const std::string& mediator_endpoint,
                         const std::string& mediator_oob_url) {
  return CheckOk(agent_config_set_label(config, label),
                 "agent_config_set_label") &&
         CheckOk(agent_config_set_wallet_key(config, wallet_key),
                 "agent_config_set_wallet_key") &&
         CheckOk(agent_config_set_storage_path(config, sqlite_url),
                 "agent_config_set_storage_path") &&
         CheckOk(agent_config_set_auto_accept_connections(config, 1),
                 "agent_config_set_auto_accept_connections") &&
         CheckOk(agent_config_set_auto_create_did(config, 1),
                 "agent_config_set_auto_create_did") &&
         CheckOk(agent_config_set_invitation_url_base(config,
                                                      mediator_endpoint.c_str()),
                 "agent_config_set_invitation_url_base") &&
         CheckOk(agent_config_add_endpoint(config, mediator_endpoint.c_str()),
                 "agent_config_add_endpoint") &&
         CheckOk(agent_config_enable_mediation_recipient(config),
                 "agent_config_enable_mediation_recipient") &&
         CheckOk(agent_config_set_mediator_url(config, mediator_oob_url.c_str()),
                 "agent_config_set_mediator_url");
}

bool BuildAndInitializeLocalAgent(const char* agent_name,
                                  const char* label,
                                  const char* wallet_key,
                                  const char* sqlite_url,
                                  const std::string& mediator_endpoint,
                                  const std::string& mediator_oob_url,
                                  AgentOpaque** out_agent) {
  AgentConfigOpaque* config = agent_config_new();
  if (config == nullptr) {
    std::cerr << "[ERROR] agent_config_new returned nullptr for " << agent_name
              << "\n";
    return false;
  }

  if (!ConfigureLocalAgent(config, label, wallet_key, sqlite_url,
                           mediator_endpoint, mediator_oob_url)) {
    agent_config_free(config);
    return false;
  }

  AgentOpaque* agent = nullptr;
  if (!CheckOk(agent_build(config, &agent), "agent_build")) {
    agent_config_free(config);
    return false;
  }
  config = nullptr;

  if (agent == nullptr) {
    std::cerr << "[ERROR] agent_build returned null for " << agent_name << "\n";
    return false;
  }

  if (!CheckOk(agent_set_event_callback(agent, OnLocalAgentEvent,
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

void PrintConnectionsLocal(const char* agent_name, AgentOpaque* agent) {
  char* connections_json = nullptr;
  if (CheckOk(agent_get_all_connections(agent, &connections_json),
              "agent_get_all_connections")) {
    std::cout << "[INFO][" << agent_name << "] connections="
              << CopyAndFreeRustString(connections_json) << "\n";
  }
}

bool CreateInvitationWithGoalLocal(AgentOpaque* agent,
                                   const char* label,
                                   char** out_oob_id,
                                   char** out_invitation_url) {
  auto* fn = GetCreateInvitationWithGoalFnLocal();
  if (!fn) {
    std::cerr << "[ERROR] Goal create API not found in agent_ffi.dll. "
              << "Rebuild/copy the latest DLL with goal support.\n";
    return false;
  }
  return CheckOk(
      fn(agent, label, kGoalCode, kGoal, out_oob_id, out_invitation_url),
      "agent_create_invitation_with_goal");
}

bool AcceptInvitationWithGoalLocal(AgentOpaque* agent,
                                   const char* invitation_url,
                                   char** out_connection_id) {
  auto* fn = GetAcceptInvitationWithGoalFnLocal();
  if (!fn) {
    std::cerr << "[ERROR] Goal accept API not found in agent_ffi.dll.\n";
    return false;
  }
  return CheckOk(
      fn(agent, invitation_url, kGoalCode, kGoal, out_connection_id),
      "agent_accept_invitation_with_goal");
}

}  // namespace

int RunLocalMediatorDemo() {
  const std::string endpoint = MediatorEndpoint();
  std::cout << "=== agent_ffi C++ LOCAL mediator demo ===\n";
  std::cout << "Mediator endpoint: " << endpoint << "\n";

  std::string mediator_oob_url;
  if (!FetchLocalInvitationUrl(endpoint, mediator_oob_url)) {
    return 1;
  }
  std::cout << "Fetched OOB invitation URL from mediator:\n"
            << mediator_oob_url << "\n";

  if (!CheckOk(agent_ffi_init(), "agent_ffi_init")) {
    return 1;
  }

  AgentOpaque* agent_a = nullptr;
  AgentOpaque* agent_b = nullptr;
  char* oob_id = nullptr;
  char* invitation_url = nullptr;
  char* b_connection_id = nullptr;
  int exit_code = 1;

  if (!BuildAndInitializeLocalAgent("A", "Agent A (local)",
                                    "dev-wallet-key-agent-a-local",
                                    "sqlite://./agent_a_local.db",
                                    endpoint, mediator_oob_url, &agent_a) ||
      !BuildAndInitializeLocalAgent("B", "Agent B (local)",
                                    "dev-wallet-key-agent-b-local",
                                    "sqlite://./agent_b_local.db",
                                    endpoint, mediator_oob_url, &agent_b)) {
    goto cleanup;
  }

  PrintConnectionsLocal("A", agent_a);
  PrintConnectionsLocal("B", agent_b);

  if (!CreateInvitationWithGoalLocal(agent_a, "Agent A Goal Invite (local)",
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

    if (!AcceptInvitationWithGoalLocal(agent_b, invitation_url_str.c_str(),
                                       &b_connection_id)) {
      goto cleanup;
    }

    std::cout << "[OK][B] accepted goal invitation, connection id="
              << CopyAndFreeRustString(b_connection_id) << "\n";
    b_connection_id = nullptr;
  }

  std::this_thread::sleep_for(std::chrono::seconds(2));
  PrintConnectionsLocal("A", agent_a);
  PrintConnectionsLocal("B", agent_b);

  exit_code = 0;

cleanup:
  FreeRustStringIfSet(oob_id);
  FreeRustStringIfSet(invitation_url);
  FreeRustStringIfSet(b_connection_id);
  if (agent_a) agent_free(agent_a);
  if (agent_b) agent_free(agent_b);
  agent_ffi_shutdown();

  std::cout << "=== done (local mediator) ===\n";
  return exit_code;
}
