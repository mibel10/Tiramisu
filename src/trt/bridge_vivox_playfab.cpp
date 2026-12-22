// tiramisu/src/trt/bridge_vivox_playfab.cpp
// Honest offline-safe Vivox Core (vx_sdk) and PlayFab (Core / Services /
// Multiplayer lobby+matchmaking / Party) runtime bridges.
//
// Why this shape: titles that import these DLLs usually treat voice /
// PlayFab as optional-but-probed. A missing import stops the guest; a
// fake "logged in" poisons every later call. So:
//   - Local lifecycle succeeds for real (vx_initialize3, PFInitialize,
//     PFMultiplayerInitialize, PartyManager::Initialize) because the
//     local state behind it (message queue, config handles, mute/volume
//     preferences, device enumeration) is real.
//   - Service operations fail named in each SDK's own error space:
//     Vivox responses carry return_code=1 with a VxcErrors status_code
//     (VxErrorConnectionTerminated 5003 for the missing service route),
//     PlayFab async logins complete with E_HC_NO_NETWORK (0x89235006,
//     the documented network-failure HRESULT), lobby create/join deliver
//     their Completed state change with that result, Party calls return
//     documented PartyError values. Nothing waits forever: every async
//     start is matched by a delivered failure completion.
//   - No fabricated identity: no entity handle, session ticket, entity
//     token, Vivox account/session handle, lobby connection string or
//     Party network descriptor is ever produced. Device enumeration is
//     truthfully empty (no fake microphone).
// Parked, named: real Vivox/PlayFab service connectivity (needs title
// credentials + network), Vivox access-token minting
// (vx_debug_generate_token returns NULL), TTS, Party object graph below
// PartyManager (devices/chat controls/endpoints: CreateLocalUser fails
// first because no entity token can exist offline), matchmaking async
// state-change layouts (ticket creation fails synchronously named
// instead of guessing enum values), x86 Party thiscall exports (the
// generic x86 dispatcher does not pass ECX `this`; x64 mangled names
// are registered, where `this` arrives as the first argument).
#include "bridge_vivox_playfab.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

// ---- shared allocation header -------------------------------------------
// Guest-visible Vivox messages/structs are allocated with a small host
// header in front of the payload so destroy/free can tell our memory
// from foreign pointers and release owned strings. The guest only ever
// sees the payload pointer.
constexpr u32 k_alloc_magic = 0x56585046u;  // "VXPF"
struct alloc_hdr {
  u32 magic;
  u32 reserved;
  char* owned1;
  char* owned2;
};
constexpr size_t k_hdr_size = 32;  // keeps payload 16-byte aligned

void* alloc_payload(size_t bytes) {
  void* raw = calloc(1, k_hdr_size + bytes);
  if (!raw) return nullptr;
  auto* hdr = static_cast<alloc_hdr*>(raw);
  hdr->magic = k_alloc_magic;
  return static_cast<u8*>(raw) + k_hdr_size;
}

alloc_hdr* hdr_of(void* payload) {
  if (!payload) return nullptr;
  auto* hdr = reinterpret_cast<alloc_hdr*>(static_cast<u8*>(payload) - k_hdr_size);
  return hdr->magic == k_alloc_magic ? hdr : nullptr;
}

void free_payload(void* payload) {
  alloc_hdr* hdr = hdr_of(payload);
  if (!hdr) return;  // foreign pointer: never free what we did not allocate
  hdr->magic = 0;
  free(hdr->owned1);
  free(hdr->owned2);
  free(hdr);
}

char* dup_str(const char* s) {
  if (!s) return nullptr;
  size_t n = strlen(s) + 1;
  char* p = static_cast<char*>(malloc(n));
  if (p) memcpy(p, s, n);
  return p;
}

void put_u32(void* base, size_t off, u32 v) {
  memcpy(static_cast<u8*>(base) + off, &v, sizeof(v));
}
void put_i32(void* base, size_t off, int v) {
  memcpy(static_cast<u8*>(base) + off, &v, sizeof(v));
}
u32 get_u32(const void* base, size_t off) {
  u32 v = 0;
  memcpy(&v, static_cast<const u8*>(base) + off, sizeof(v));
  return v;
}
int get_i32(const void* base, size_t off) {
  int v = 0;
  memcpy(&v, static_cast<const u8*>(base) + off, sizeof(v));
  return v;
}
void put_ptr(void* base, size_t off, const void* p, int ptr_size) {
  if (ptr_size == 8) {
    u64 v = static_cast<u64>(reinterpret_cast<uintptr_t>(p));
    memcpy(static_cast<u8*>(base) + off, &v, sizeof(v));
  } else {
    u32 v = static_cast<u32>(reinterpret_cast<uintptr_t>(p));
    memcpy(static_cast<u8*>(base) + off, &v, sizeof(v));
  }
}
void* get_ptr(const void* base, size_t off, int ptr_size) {
  if (ptr_size == 8) {
    u64 v = 0;
    memcpy(&v, static_cast<const u8*>(base) + off, sizeof(v));
    return reinterpret_cast<void*>(static_cast<uintptr_t>(v));
  }
  u32 v = 0;
  memcpy(&v, static_cast<const u8*>(base) + off, sizeof(v));
  return reinterpret_cast<void*>(static_cast<uintptr_t>(v));
}

}  // namespace

// ==========================================================================
// Vivox Core SDK (vx_sdk.dll / vivoxsdk.dll)
// ==========================================================================
namespace {

// VxcErrors.h values (documented error-code table).
constexpr int kVxSuccess = 0;                    // VxErrorSuccess
constexpr int kVxNoMessage = -1;                 // VxErrorNoMessageAvailable
constexpr int kVxTargetDoesNotExist = 1001;      // VxErrorTargetObjectDoesNotExist
constexpr int kVxInvalidArgument = 1008;         // VxErrorInvalidArgument
constexpr int kVxNotInitialized = 1012;          // VxErrorNotInitialized
constexpr int kVxNotImplemented = 1017;          // VxErrorNotImplemented
constexpr int kVxInvalidState = 1019;            // VxErrorInvalidState
constexpr int kVxAlreadyInitialized = 1085;      // VxErrorAlreadyInitialized
constexpr int kVxConnectionTerminated = 5003;    // VxErrorConnectionTerminated
// vx_get_message poll results. AVAILABLE/NO_MESSAGE line up with
// VxErrorSuccess/VxErrorNoMessageAvailable; FAILURE is the remaining
// documented outcome (SDK not initialized).
constexpr int kVxGetAvailable = 0;   // VX_GET_MESSAGE_AVAILABLE
constexpr int kVxGetNoMessage = -1;  // VX_GET_MESSAGE_NO_MESSAGE
constexpr int kVxGetFailure = -2;    // VX_GET_MESSAGE_FAILURE

std::atomic<bool> g_vx_initialized{false};
// Guest pointer size heuristic from vx_sdk_config_t size: the x64 config
// is ~620 bytes, the x86 config ~500. Only used to lay out response
// pointer fields and to decide whether guest callbacks are host-callable
// (x64) or guest VAs we must not call directly (x86).
std::atomic<int> g_vx_ptr_size{8};
std::mutex g_vx_mu;
std::vector<void*> g_vx_queue;  // payload pointers, FIFO
struct vx_notify { void* fn; void* cookie; };
std::vector<vx_notify> g_vx_notify_handlers;
void* g_vx_config_cb = nullptr;        // pf_sdk_message_callback (x64 only)
void* g_vx_config_cb_handle = nullptr; // callback_handle
// Real local audio preferences (no device behind them; enumeration is
// empty, levels are 0, but the preference state itself is kept).
bool g_vx_mic_muted = false;
bool g_vx_speaker_muted = false;
int g_vx_mic_volume = 50;
int g_vx_speaker_volume = 50;
int g_vx_opus_bitrate = 32000;
int g_vx_opus_complexity = 5;
int g_vx_opus_vbr = 0;
int g_vx_opus_bandwidth = 0;
bool g_vx_crash_dumps = false;
std::vector<std::pair<std::string, int>> g_vx_int_vars;

int vx_ptr_size() { return g_vx_ptr_size.load(); }
// vx_req_base: message.type, type, cookie, vcookie.
size_t vx_req_base_size() { return 8 + 2 * static_cast<size_t>(vx_ptr_size()); }
// vx_resp_base: message.type, type, return_code, status_code,
// status_string, request, extended_status_info.
size_t vx_resp_base_size() { return 16 + 3 * static_cast<size_t>(vx_ptr_size()); }

const char* vx_error_text(int code) {
  switch (code) {
    case kVxSuccess: return "VxErrorSuccess";
    case kVxNoMessage: return "VxErrorNoMessageAvailable";
    case kVxTargetDoesNotExist: return "VxErrorTargetObjectDoesNotExist";
    case kVxInvalidArgument: return "VxErrorInvalidArgument";
    case kVxNotInitialized: return "VxErrorNotInitialized";
    case kVxNotImplemented: return "VxErrorNotImplemented";
    case kVxInvalidState: return "VxErrorInvalidState";
    case kVxAlreadyInitialized: return "VxErrorAlreadyInitialized";
    case kVxConnectionTerminated:
      return "VxErrorConnectionTerminated (offline: no Vivox service route)";
    default: return "VxErrorUnknown";
  }
}

void vx_notify_message_available() {
  // Guest callbacks are only host-callable for x64 guests. x86 titles
  // poll vx_get_message (the queue is the contract either way).
  if (vx_ptr_size() != 8) return;
  std::vector<vx_notify> handlers;
  void* cfg_cb = nullptr;
  void* cfg_handle = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_vx_mu);
    handlers = g_vx_notify_handlers;
    cfg_cb = g_vx_config_cb;
    cfg_handle = g_vx_config_cb_handle;
  }
  for (const auto& h : handlers) {
    if (h.fn) {
      auto fn = reinterpret_cast<void (TRT_GUEST_ABI*)(void*)>(h.fn);
      fn(h.cookie);
    }
  }
  if (cfg_cb) {
    auto fn = reinterpret_cast<void (TRT_GUEST_ABI*)(void*)>(cfg_cb);
    fn(cfg_handle);
  }
}

void vx_enqueue(void* payload) {
  {
    std::lock_guard<std::mutex> lk(g_vx_mu);
    g_vx_queue.push_back(payload);
  }
  vx_notify_message_available();
}

// Build a vx_resp_* payload. Extra fields past the base stay zeroed,
// which is the honest value for counts/handles/lists offline; the few
// local-state responses fill their first ints explicitly by the caller.
void* vx_make_response(int resp_type, int return_code, int status_code,
                       void* request) {
  void* p = alloc_payload(1024);
  if (!p) return nullptr;
  put_u32(p, 0, 2);  // msg_response
  put_i32(p, 4, resp_type);
  put_i32(p, 8, return_code);
  put_i32(p, 12, status_code);
  char* status = dup_str(vx_error_text(status_code));
  put_ptr(p, 16, status, vx_ptr_size());
  put_ptr(p, 16 + vx_ptr_size(), request, vx_ptr_size());
  if (alloc_hdr* hdr = hdr_of(p)) hdr->owned1 = status;
  return p;
}

void vx_respond(int resp_type, int status_code, void* request) {
  void* resp = vx_make_response(resp_type, status_code == 0 ? 0 : 1,
                                status_code, request);
  if (resp) vx_enqueue(resp);
}

// vx_evt_account_login_state_change: base{message.type, type}, state,
// account_handle, status_code, status_string, cookie, vcookie. A failed
// login is reported as login_state_logged_out with a non-zero status,
// matching the documented reconnect-failure shape. account_handle stays
// NULL: no account ever existed.
void vx_enqueue_login_failed(void* request) {
  void* p = alloc_payload(1024);
  if (!p) return;
  put_u32(p, 0, 3);  // msg_event
  put_i32(p, 4, 2);  // evt_account_login_state_change
  put_i32(p, 8, 0);  // login_state_logged_out
  size_t off = 8 + static_cast<size_t>(vx_ptr_size());  // state + pad/handle slot
  if (vx_ptr_size() == 8) off = 16;                     // account_handle at 16
  put_ptr(p, off, nullptr, vx_ptr_size());
  off += static_cast<size_t>(vx_ptr_size());
  put_i32(p, off, kVxConnectionTerminated);
  off += static_cast<size_t>(vx_ptr_size());  // status_code + pad
  char* status = dup_str(vx_error_text(kVxConnectionTerminated));
  put_ptr(p, off, status, vx_ptr_size());
  off += static_cast<size_t>(vx_ptr_size());
  if (request) {
    put_ptr(p, off, get_ptr(request, 8, vx_ptr_size()), vx_ptr_size());
    put_ptr(p, off + vx_ptr_size(),
            get_ptr(request, 8 + vx_ptr_size(), vx_ptr_size()), vx_ptr_size());
  }
  if (alloc_hdr* hdr = hdr_of(p)) hdr->owned1 = status;
  vx_enqueue(p);
}

bool vx_is_local_request(int type) {
  switch (type) {
    // Teardown of things that never connected, local preferences,
    // device enumeration/levels, focus/tx selection, VAD/derumbler
    // settings, diagnostics: all completable truthfully offline.
    case 2:   // connector_initiate_shutdown
    case 4:   // account_logout (already logged out; idempotent)
    case 5:   // account_set_login_properties (local pre-login config)
    case 7:   // sessiongroup_terminate
    case 9:   // sessiongroup_remove_session
    case 10:  // sessiongroup_set_focus
    case 11:  // sessiongroup_unset_focus
    case 12:  // sessiongroup_reset_focus
    case 13:  // sessiongroup_set_tx_session
    case 14:  // sessiongroup_set_tx_all_sessions
    case 15:  // sessiongroup_set_tx_no_session
    case 19:  // session_media_disconnect
    case 21:  // session_terminate
    case 22:  // session_mute_local_speaker
    case 23:  // session_set_local_speaker_volume
    case 24:  // session_set_local_render_volume
    case 26:  // session_set_participant_volume_for_me
    case 27:  // session_set_participant_mute_for_me
    case 28:  // session_set_3d_position (local listener state)
    case 61:  // connector_mute_local_mic
    case 62:  // connector_mute_local_speaker
    case 63:  // connector_set_local_mic_volume
    case 64:  // connector_set_local_speaker_volume
    case 65:  // connector_get_local_audio_info
    case 76:  // account_create_block_rule (local enforcement list)
    case 77:  // account_delete_block_rule
    case 79:  // account_create_auto_accept_rule
    case 80:  // account_delete_auto_accept_rule
    case 87:  // aux_get_render_devices (truthfully empty)
    case 88:  // aux_get_capture_devices (truthfully empty)
    case 91:  // aux_get_mic_level (0: no capture device)
    case 92:  // aux_get_speaker_level (0)
    case 93:  // aux_set_mic_level
    case 94:  // aux_set_speaker_level
    case 96:  // aux_render_audio_stop
    case 98:  // aux_capture_audio_stop
    case 99:  // aux_global_monitor_keyboard_mouse
    case 100: // aux_set_idle_timeout
    case 115: // session_text_disconnect
    case 120: // aux_set_vad_properties
    case 121: // aux_get_vad_properties
    case 129: // aux_diagnostic_state_dump
    case 133: // sessiongroup_get_stats (zeroed local counters)
    case 135: // aux_notify_application_state_change
    case 136: // account_control_communications (local mute/block lists)
    case 140: // aux_get_derumbler_properties
    case 141: // aux_set_derumbler_properties
      return true;
    default:
      return false;
  }
}

int vx_clamp_volume(int v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }

// First int field after {base, handle} in the connector/session local
// requests. Layout assumption documented in the header comment; values
// are clamped so a layout drift can only skew a local preference.
int vx_req_local_int(void* req) {
  size_t off = vx_req_base_size() + static_cast<size_t>(vx_ptr_size());
  return get_i32(req, off);
}

int vx_issue(void* request) {
  if (!g_vx_initialized.load()) return kVxNotInitialized;
  if (!request) return kVxInvalidArgument;
  const int type = get_i32(request, 4);
  if (type <= 0 || type >= 156) {
    vx_respond(type, kVxInvalidArgument, request);
    return kVxSuccess;
  }
  {
    std::lock_guard<std::mutex> lk(g_vx_mu);
    switch (type) {
      case 61: g_vx_mic_muted = vx_req_local_int(request) != 0; break;
      case 62: case 22: g_vx_speaker_muted = vx_req_local_int(request) != 0; break;
      case 63: case 93: g_vx_mic_volume = vx_clamp_volume(vx_req_local_int(request)); break;
      case 64: case 23: case 24: case 94:
        g_vx_speaker_volume = vx_clamp_volume(vx_req_local_int(request));
        break;
      default: break;
    }
  }
  if (vx_is_local_request(type)) {
    void* resp = vx_make_response(type, 0, kVxSuccess, request);
    if (resp) {
      if (type == 65) {  // get_local_audio_info: muted flags + volumes
        size_t off = vx_resp_base_size();
        std::lock_guard<std::mutex> lk(g_vx_mu);
        put_i32(resp, off, g_vx_mic_muted ? 1 : 0);
        put_i32(resp, off + 4, g_vx_speaker_muted ? 1 : 0);
        put_i32(resp, off + 8, g_vx_mic_volume);
        put_i32(resp, off + 12, g_vx_speaker_volume);
      }
      vx_enqueue(resp);
    }
    return kVxSuccess;
  }
  // Everything else needs the Vivox service. Device selection fails
  // because the enumerated device list is empty; the rest fail because
  // there is no service route. Login additionally delivers the
  // login-state event titles wait on.
  const int status = (type == 89 || type == 90 || type == 95 || type == 97)
                         ? kVxTargetDoesNotExist
                         : kVxConnectionTerminated;
  vx_respond(type, status, request);
  if (type == 3 || type == 131 || type == 132) vx_enqueue_login_failed(request);
  return kVxSuccess;
}

void vx_note_config_size(size_t config_size) {
  if (config_size >= 560) g_vx_ptr_size.store(8);
  else if (config_size > 0) g_vx_ptr_size.store(4);
}

}  // namespace

extern "C" {

int TRT_GUEST_ABI vx_get_default_config3(void* config, size_t config_size) {
  if (!config || config_size == 0) return kVxInvalidArgument;
  vx_note_config_size(config_size);
  memset(config, 0, config_size);
  // num_codec_threads / num_voice_threads / num_web_threads: client SDK
  // requires 1. The rest of the zeroed config is the documented default
  // shape; callback fields are the title's to fill in afterwards.
  if (config_size >= 12) {
    put_i32(config, 0, 1);
    put_i32(config, 4, 1);
    put_i32(config, 8, 1);
  }
  return kVxSuccess;
}

int TRT_GUEST_ABI vx_initialize3(void* config, size_t config_size) {
  if (g_vx_initialized.load()) return kVxAlreadyInitialized;
  if (config) {
    vx_note_config_size(config_size);
    // Capture pf_sdk_message_callback only when the layout is certainly
    // the x64 one (callback_handle at 384, pf_logging_callback at 392,
    // pf_sdk_message_callback at 400 in vx_sdk_config_t).
    if (config_size >= 560) {
      std::lock_guard<std::mutex> lk(g_vx_mu);
      g_vx_config_cb_handle = get_ptr(config, 384, 8);
      g_vx_config_cb = get_ptr(config, 400, 8);
    }
  }
  g_vx_initialized.store(true);
  trt_core_log("vivox: vx_initialize3 -> success (offline; no service route)");
  return kVxSuccess;
}

int TRT_GUEST_ABI vx_initialize(void) { return vx_initialize3(nullptr, 0); }

int TRT_GUEST_ABI vx_uninitialize(void) {
  std::vector<void*> queued;
  {
    std::lock_guard<std::mutex> lk(g_vx_mu);
    queued.swap(g_vx_queue);
    g_vx_notify_handlers.clear();
    g_vx_config_cb = nullptr;
    g_vx_config_cb_handle = nullptr;
  }
  for (void* p : queued) free_payload(p);
  g_vx_initialized.store(false);
  return kVxSuccess;
}

int TRT_GUEST_ABI vx_is_initialized(void) {
  return g_vx_initialized.load() ? 1 : 0;
}

int TRT_GUEST_ABI vx_get_message(void** message) {
  if (!message) return kVxGetFailure;
  *message = nullptr;
  if (!g_vx_initialized.load()) return kVxGetFailure;
  std::lock_guard<std::mutex> lk(g_vx_mu);
  if (g_vx_queue.empty()) return kVxGetNoMessage;
  *message = g_vx_queue.front();
  g_vx_queue.erase(g_vx_queue.begin());
  return kVxGetAvailable;
}

void* TRT_GUEST_ABI vx_wait_for_message(int ms_timeout) {
  // Bounded wait: poll the queue until the caller's timeout. A negative
  // timeout is treated as "check once" rather than blocking forever on
  // a service that will never produce a message.
  const int budget = ms_timeout < 0 ? 0 : ms_timeout;
  for (int waited = 0;; waited += 5) {
    void* msg = nullptr;
    if (vx_get_message(&msg) == kVxGetAvailable) return msg;
    if (waited >= budget) return nullptr;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

int TRT_GUEST_ABI vx_destroy_message(void* message) {
  free_payload(message);
  return kVxSuccess;
}

int TRT_GUEST_ABI vx_issue_request3(void* request, int* request_count) {
  const int rc = vx_issue(request);
  if (request_count) {
    std::lock_guard<std::mutex> lk(g_vx_mu);
    *request_count = static_cast<int>(g_vx_queue.size());
  }
  return rc;
}
int TRT_GUEST_ABI vx_issue_request2(void* request) {
  return vx_issue_request3(request, nullptr);
}
int TRT_GUEST_ABI vx_issue_request(void* request) {
  return vx_issue_request3(request, nullptr);
}

int TRT_GUEST_ABI vx_register_message_notification_handler(void* handler,
                                                           void* cookie) {
  if (!handler) return kVxInvalidArgument;
  std::lock_guard<std::mutex> lk(g_vx_mu);
  g_vx_notify_handlers.push_back({handler, cookie});
  return kVxSuccess;
}

int TRT_GUEST_ABI vx_unregister_message_notification_handler(void* handler,
                                                             void* cookie) {
  std::lock_guard<std::mutex> lk(g_vx_mu);
  for (size_t i = 0; i < g_vx_notify_handlers.size(); ++i) {
    if (g_vx_notify_handlers[i].fn == handler &&
        g_vx_notify_handlers[i].cookie == cookie) {
      g_vx_notify_handlers.erase(g_vx_notify_handlers.begin() +
                                 static_cast<long>(i));
      break;
    }
  }
  return kVxSuccess;
}

}  // extern "C"

extern "C" {

// ---- Vivox strings / version / time (truthful local answers) ----
const char* TRT_GUEST_ABI vx_get_error_string(int code) {
  return vx_error_text(code);
}
const char* TRT_GUEST_ABI vx_get_sdk_version_info(void) {
  return "tiramisu-offline (Vivox Core API surface, no service)";
}
const char* TRT_GUEST_ABI vx_get_sdk_version_info_ex(void) {
  return vx_get_sdk_version_info();
}
const char* TRT_GUEST_ABI vx_get_request_type_string(int t) {
  switch (t) {
    case 1: return "req_connector_create";
    case 3: return "req_account_login";
    case 6: return "req_sessiongroup_create";
    case 8: return "req_sessiongroup_add_session";
    case 131: return "req_account_anonymous_login";
    case 132: return "req_account_authtoken_login";
    default: return "req_unknown";
  }
}
const char* TRT_GUEST_ABI vx_get_response_type_string(int t) {
  switch (t) {
    case 1: return "resp_connector_create";
    case 3: return "resp_account_login";
    case 6: return "resp_sessiongroup_create";
    case 8: return "resp_sessiongroup_add_session";
    case 131: return "resp_account_anonymous_login";
    case 132: return "resp_account_authtoken_login";
    default: return "resp_unknown";
  }
}
const char* TRT_GUEST_ABI vx_get_event_type_string(int t) {
  switch (t) {
    case 2: return "evt_account_login_state_change";
    case 20: return "evt_media_stream_updated";
    case 21: return "evt_text_stream_updated";
    case 53: return "evt_connection_state_changed";
    default: return "evt_unknown";
  }
}
const char* TRT_GUEST_ABI vx_get_login_state_string(int t) {
  switch (t) {
    case 0: return "login_state_logged_out";
    case 1: return "login_state_logged_in";
    case 2: return "login_state_logging_in";
    case 3: return "login_state_logging_out";
    case 4: return "login_state_resetting";
    case 100: return "login_state_error";
    default: return "login_state_unknown";
  }
}
const char* TRT_GUEST_ABI vx_get_connection_state_string(int t) {
  switch (t) {
    case 0: return "connection_state_disconnected";
    case 1: return "connection_state_connected";
    case 3: return "connection_state_recovering";
    case 4: return "connection_state_failed_to_recover";
    case 5: return "connection_state_recovered";
    default: return "connection_state_unknown";
  }
}
const char* TRT_GUEST_ABI vx_get_log_level_string(int level) {
  switch (level) {
    case -1: return "log_none";
    case 0: return "log_error";
    case 1: return "log_warning";
    case 2: return "log_info";
    case 3: return "log_debug";
    case 4: return "log_trace";
    default: return "log_unknown";
  }
}

static u64 vx_now_ms() {
  using namespace std::chrono;
  return static_cast<u64>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
          .count());
}
u64 TRT_GUEST_ABI vx_get_time_ms(void) { return vx_now_ms(); }
u64 TRT_GUEST_ABI vx_get_time_milli_seconds(void) { return vx_now_ms(); }
u64 TRT_GUEST_ABI vx_get_time_micro_seconds(void) {
  using namespace std::chrono;
  return static_cast<u64>(
      duration_cast<microseconds>(steady_clock::now().time_since_epoch())
          .count());
}
i64 TRT_GUEST_ABI vx_sleep_milli_seconds(u64 ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  return static_cast<i64>(ms);
}

// ---- Vivox memory (real allocator; paired with vx_free/vx_unallocate) ----
char* TRT_GUEST_ABI vx_strdup(const char* s) { return dup_str(s); }
int TRT_GUEST_ABI vx_free(char* p) {
  free(p);
  return kVxSuccess;
}
void* TRT_GUEST_ABI vx_allocate(size_t n) { return malloc(n ? n : 1); }
void* TRT_GUEST_ABI vx_calloc(size_t num, size_t bytes) {
  return calloc(num ? num : 1, bytes ? bytes : 1);
}
void* TRT_GUEST_ABI vx_reallocate(void* p, size_t n) {
  return realloc(p, n ? n : 1);
}
int TRT_GUEST_ABI vx_unallocate(void* p) {
  free(p);
  return kVxSuccess;
}
void* TRT_GUEST_ABI vx_allocate_aligned(size_t alignment, size_t size) {
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* p = nullptr;
  if (posix_memalign(&p, alignment, size ? size : alignment) != 0)
    return nullptr;
  return p;
}
int TRT_GUEST_ABI vx_unallocate_aligned(void* p) {
  free(p);
  return kVxSuccess;
}
void TRT_GUEST_ABI vx_set_force_pooled_allocator(int enable) { (void)enable; }
int TRT_GUEST_ABI vx_cookie_create(const char* value, char** cookie) {
  if (!cookie) return kVxInvalidArgument;
  *cookie = dup_str(value ? value : "");
  return *cookie ? kVxSuccess : kVxInvalidState;
}
int TRT_GUEST_ABI vx_cookie_free(char** cookie) {
  if (!cookie) return kVxInvalidArgument;
  free(*cookie);
  *cookie = nullptr;
  return kVxSuccess;
}

// ---- Vivox local settings / diagnostics ----
unsigned TRT_GUEST_ABI vx_get_available_codecs_mask(void) { return 0; }
unsigned TRT_GUEST_ABI vx_get_default_codecs_mask(void) { return 0; }
int TRT_GUEST_ABI vx_opus_set_bit_rate(int v) {
  std::lock_guard<std::mutex> lk(g_vx_mu);
  g_vx_opus_bitrate = v;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_opus_get_bit_rate(int* out) {
  if (!out) return kVxInvalidArgument;
  std::lock_guard<std::mutex> lk(g_vx_mu);
  *out = g_vx_opus_bitrate;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_opus_set_complexity(int v) {
  std::lock_guard<std::mutex> lk(g_vx_mu);
  g_vx_opus_complexity = v;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_opus_get_complexity(int* out) {
  if (!out) return kVxInvalidArgument;
  std::lock_guard<std::mutex> lk(g_vx_mu);
  *out = g_vx_opus_complexity;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_opus_set_vbr_mode(int v) {
  std::lock_guard<std::mutex> lk(g_vx_mu);
  g_vx_opus_vbr = v;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_opus_get_vbr_mode(int* out) {
  if (!out) return kVxInvalidArgument;
  std::lock_guard<std::mutex> lk(g_vx_mu);
  *out = g_vx_opus_vbr;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_opus_set_bandwidth(int v) {
  std::lock_guard<std::mutex> lk(g_vx_mu);
  g_vx_opus_bandwidth = v;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_opus_get_bandwidth(int* out) {
  if (!out) return kVxInvalidArgument;
  std::lock_guard<std::mutex> lk(g_vx_mu);
  *out = g_vx_opus_bandwidth;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_get_int_var(const char* name, int* out) {
  if (!name || !out) return kVxInvalidArgument;
  std::lock_guard<std::mutex> lk(g_vx_mu);
  for (const auto& kv : g_vx_int_vars) {
    if (kv.first == name) {
      *out = kv.second;
      return kVxSuccess;
    }
  }
  return kVxTargetDoesNotExist;
}
int TRT_GUEST_ABI vx_set_int_var(const char* name, int value) {
  if (!name) return kVxInvalidArgument;
  std::lock_guard<std::mutex> lk(g_vx_mu);
  for (auto& kv : g_vx_int_vars) {
    if (kv.first == name) {
      kv.second = value;
      return kVxSuccess;
    }
  }
  g_vx_int_vars.emplace_back(name, value);
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_on_application_exit(void) { return kVxSuccess; }
int TRT_GUEST_ABI vx_get_crash_dump_count(void) { return 0; }
int TRT_GUEST_ABI vx_set_crash_dump_generation_enabled(int v) {
  std::lock_guard<std::mutex> lk(g_vx_mu);
  g_vx_crash_dumps = v != 0;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_get_crash_dump_generation(void) {
  std::lock_guard<std::mutex> lk(g_vx_mu);
  return g_vx_crash_dumps ? 1 : 0;
}
char* TRT_GUEST_ABI vx_read_crash_dump(int index) {
  (void)index;
  return nullptr;
}
i64 TRT_GUEST_ABI vx_get_crash_dump_timestamp(int index) {
  (void)index;
  return 0;
}
int TRT_GUEST_ABI vx_delete_crash_dump(int index) {
  (void)index;
  return kVxTargetDoesNotExist;
}
int TRT_GUEST_ABI vx_register_logging_initialization(
    int log_type, const char* folder, const char* prefix, const char* suffix,
    int log_level, void* handler) {
  (void)log_type; (void)folder; (void)prefix; (void)suffix;
  (void)log_level; (void)handler;
  return kVxSuccess;  // accepted; no log file is produced offline
}
int TRT_GUEST_ABI vx_unregister_logging_handler(void* handler, void* cookie) {
  (void)handler; (void)cookie;
  return kVxSuccess;
}
char* TRT_GUEST_ABI vx_get_log_file_path(void) { return nullptr; }
int TRT_GUEST_ABI vx_set_message_rate_params(unsigned bucket, float speed,
                                             int fill) {
  (void)bucket; (void)speed; (void)fill;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_set_default_message_rate_params(void) {
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_android_set_mic_mute(int mute) {
  std::lock_guard<std::mutex> lk(g_vx_mu);
  g_vx_mic_muted = mute != 0;
  return kVxSuccess;
}

// ---- Vivox named failures (service / unsupported, never fake success) ----
int TRT_GUEST_ABI vx_set_out_of_process_server_address(const char* address,
                                                       unsigned short port) {
  (void)address; (void)port;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_create_account(const char* server, const char* admin,
                                    const char* admin_pw, const char* uname,
                                    const char* pw) {
  (void)server; (void)admin; (void)admin_pw; (void)uname; (void)pw;
  return kVxConnectionTerminated;
}
int TRT_GUEST_ABI vx_debug_call(void* p) {
  (void)p;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_get_system_stats(void* stats) {
  (void)stats;
  return kVxNotImplemented;
}
char* TRT_GUEST_ABI vx_debug_generate_token(
    const char* issuer, i64 expiration, const char* vxa, u64 serial,
    const char* subject, const char* from_uri, const char* to_uri,
    const unsigned char* key, size_t key_len) {
  // Minting access tokens is parked: no fabricated credentials, even
  // with a caller-supplied key, in an offline runtime.
  (void)issuer; (void)expiration; (void)vxa; (void)serial; (void)subject;
  (void)from_uri; (void)to_uri; (void)key; (void)key_len;
  trt_core_log("vivox: vx_debug_generate_token -> NULL (token minting parked)");
  return nullptr;
}
unsigned TRT_GUEST_ABI vx_get_http(const char* url, unsigned* response_code,
                                   char** content, size_t* content_len,
                                   char** content_type,
                                   size_t* content_type_len) {
  (void)url;
  if (response_code) *response_code = 0;
  if (content) *content = nullptr;
  if (content_len) *content_len = 0;
  if (content_type) *content_type = nullptr;
  if (content_type_len) *content_type_len = 0;
  return kVxConnectionTerminated;
}
int TRT_GUEST_ABI vx_free_http(char** content, char** content_type) {
  if (content) { free(*content); *content = nullptr; }
  if (content_type) { free(*content_type); *content_type = nullptr; }
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_apply_font_to_file(const char* font, const char* in,
                                        const char* out) {
  (void)font; (void)in; (void)out;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_apply_font_to_file_return_energy_ratio(
    const char* font, const char* in, const char* out, double* ratio) {
  (void)font; (void)in; (void)out;
  if (ratio) *ratio = 0.0;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_apply_font_to_vxz_file_return_energy_ratio(
    const char* font, const char* in, const char* out, double* ratio) {
  return vx_apply_font_to_file_return_energy_ratio(font, in, out, ratio);
}
void* TRT_GUEST_ABI vx_copy_audioBuffer(void* buf) {
  (void)buf;
  return nullptr;
}
double TRT_GUEST_ABI vx_get_audioBuffer_duration(void* buf) {
  (void)buf;
  return 0.0;
}
int TRT_GUEST_ABI vx_get_audioBuffer_sample_rate(void* buf) {
  (void)buf;
  return 0;
}
int TRT_GUEST_ABI vx_free_audioBuffer(void** buf) {
  if (buf) *buf = nullptr;
  return kVxSuccess;
}
int TRT_GUEST_ABI vx_export_audioBuffer_to_pcm(void* buf, short* pcm,
                                               int max_samples) {
  (void)buf; (void)pcm; (void)max_samples;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_export_audioBuffer_to_wav_file(void* buf,
                                                    const char* out) {
  (void)buf; (void)out;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_export_audioBuffer_to_memory(void* buf, short** out,
                                                  int* samples, int* rate,
                                                  int* channels) {
  (void)buf;
  if (out) *out = nullptr;
  if (samples) *samples = 0;
  if (rate) *rate = 0;
  if (channels) *channels = 0;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_request_to_xml(void* req, char** xml) {
  (void)req;
  if (xml) *xml = nullptr;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_response_to_xml(void* resp, char** xml) {
  (void)resp;
  if (xml) *xml = nullptr;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_event_to_xml(void* evt, char** xml) {
  (void)evt;
  if (xml) *xml = nullptr;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_xml_to_request(const char* xml, void** req, char** err) {
  (void)xml;
  if (req) *req = nullptr;
  if (err) *err = dup_str("XML request parsing not implemented offline");
  return 0;  // req_none
}
int TRT_GUEST_ABI vx_xml_to_response(const char* xml, void** resp, char** err) {
  (void)xml;
  if (resp) *resp = nullptr;
  if (err) *err = dup_str("XML response parsing not implemented offline");
  return 0;  // resp_none
}
int TRT_GUEST_ABI vx_xml_to_event(const char* xml, void** evt, char** err) {
  (void)xml;
  if (evt) *evt = nullptr;
  if (err) *err = dup_str("XML event parsing not implemented offline");
  return 0;  // evt_none
}
int TRT_GUEST_ABI vx_get_message_type(const char* xml) {
  (void)xml;
  return 0;  // msg_none
}
int TRT_GUEST_ABI vx_crash_test(int crash_type) {
  (void)crash_type;
  return kVxNotImplemented;  // never crash the title on request
}
int TRT_GUEST_ABI vx_cpumonitor_start(int interval, int report) {
  (void)interval; (void)report;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_cpumonitor_stop(void) { return kVxSuccess; }
int TRT_GUEST_ABI vx_cpumonitor_start_eater(int nthreads, int priority) {
  (void)nthreads; (void)priority;
  return kVxNotImplemented;
}
int TRT_GUEST_ABI vx_cpumonitor_stop_eater(void) { return kVxSuccess; }
int TRT_GUEST_ABI vx_get_dump_memory_interval(void) { return 0; }
int TRT_GUEST_ABI vx_internal_enable_debug_mode_disable_strict_checks(void) {
  return kVxNotImplemented;
}

// ---- Vivox URI formatting (pure local string work, no account made) ----
static char* vx_format_uri(const char* fmt, const char* a, const char* b,
                           const char* c) {
  char buf[512];
  snprintf(buf, sizeof(buf), fmt, a ? a : "", b ? b : "", c ? c : "");
  return dup_str(buf);
}
char* TRT_GUEST_ABI vx_get_user_uri(const char* name, const char* realm,
                                    const char* issuer) {
  return vx_format_uri("sip:.%s.%s@%s", issuer, name, realm);
}
char* TRT_GUEST_ABI vx_get_general_channel_uri(const char* name,
                                               const char* realm,
                                               const char* issuer) {
  return vx_format_uri("sip:confctl-g-%s.%s@%s", issuer, name, realm);
}
char* TRT_GUEST_ABI vx_get_echo_channel_uri(const char* name,
                                            const char* realm,
                                            const char* issuer) {
  return vx_format_uri("sip:confctl-e-%s.%s@%s", issuer, name, realm);
}
char* TRT_GUEST_ABI vx_get_positional_channel_uri(
    const char* name, const char* realm, int max_range,
    int clamping_distance, double rolloff, int distance_model,
    const char* issuer) {
  (void)max_range; (void)clamping_distance; (void)rolloff;
  (void)distance_model;
  return vx_format_uri("sip:confctl-p-%s.%s@%s", issuer, name, realm);
}
char* TRT_GUEST_ABI vx_uri_to_string(int is_multitenant, const char* uri) {
  (void)is_multitenant;
  return dup_str(uri ? uri : "");
}
static std::atomic<unsigned> g_vx_random_seq{0};
static char* vx_random_id(const char* prefix) {
  unsigned seq = g_vx_random_seq.fetch_add(1);
  u64 t = vx_now_ms();
  char buf[256];
  snprintf(buf, sizeof(buf), "%s%llx%u", prefix ? prefix : "",
           static_cast<unsigned long long>(t ^ (t >> 17)), seq);
  return dup_str(buf);
}
char* TRT_GUEST_ABI vx_get_random_user_id(const char* prefix) {
  return vx_random_id(prefix);
}
char* TRT_GUEST_ABI vx_get_random_user_id_ex(const char* prefix,
                                             const char* issuer) {
  (void)issuer;
  return vx_random_id(prefix);
}
char* TRT_GUEST_ABI vx_get_random_channel_uri(const char* prefix,
                                              const char* realm) {
  (void)realm;
  return vx_random_id(prefix);
}
char* TRT_GUEST_ABI vx_get_random_channel_uri_ex(const char* prefix,
                                                 const char* realm,
                                                 const char* issuer) {
  (void)realm; (void)issuer;
  return vx_random_id(prefix);
}

}  // extern "C"

// ---- Vivox request/struct allocation ----
// Request objects are real zeroed allocations with the documented
// vx_req_base header (message.type=msg_request, type) so titles can fill
// fields and issue them; vx_issue_request3 reads the type back. Struct
// create/free pairs are the same allocator with generous payloads.
namespace {
int vx_req_create_impl(void** out, int type) {
  if (!out) return kVxInvalidArgument;
  void* p = alloc_payload(1024);
  if (!p) { *out = nullptr; return kVxInvalidState; }
  put_u32(p, 0, 1);  // msg_request
  put_i32(p, 4, type);
  *out = p;
  return kVxSuccess;
}
int vx_struct_create_impl(void** out) {
  if (!out) return kVxInvalidArgument;
  void* p = alloc_payload(1024);
  if (!p) { *out = nullptr; return kVxInvalidState; }
  *out = p;
  return kVxSuccess;
}
int vx_struct_free_impl(void* p) {
  free_payload(p);
  return kVxSuccess;
}
int vx_list_create_impl(int size, void*** out) {
  if (!out || size < 0) return kVxInvalidArgument;
  void** list = static_cast<void**>(calloc(size ? size : 1, sizeof(void*)));
  if (!list) { *out = nullptr; return kVxInvalidState; }
  for (int i = 0; i < size; ++i) list[i] = alloc_payload(1024);
  *out = list;
  return kVxSuccess;
}
int vx_list_free_impl(void** list, int size) {
  if (!list) return kVxSuccess;
  for (int i = 0; i < size; ++i) free_payload(list[i]);
  free(list);
  return kVxSuccess;
}
}  // namespace

extern "C" {
#define VX_REQ_CREATE(name, type) \
  int TRT_GUEST_ABI vx_req_##name##_create(void** req) { \
    return vx_req_create_impl(req, type); \
  }

VX_REQ_CREATE(connector_create, 1)
VX_REQ_CREATE(connector_initiate_shutdown, 2)
VX_REQ_CREATE(account_login, 3)
VX_REQ_CREATE(account_logout, 4)
VX_REQ_CREATE(account_set_login_properties, 5)
VX_REQ_CREATE(sessiongroup_create, 6)
VX_REQ_CREATE(sessiongroup_terminate, 7)
VX_REQ_CREATE(sessiongroup_add_session, 8)
VX_REQ_CREATE(sessiongroup_remove_session, 9)
VX_REQ_CREATE(sessiongroup_set_focus, 10)
VX_REQ_CREATE(sessiongroup_unset_focus, 11)
VX_REQ_CREATE(sessiongroup_reset_focus, 12)
VX_REQ_CREATE(sessiongroup_set_tx_session, 13)
VX_REQ_CREATE(sessiongroup_set_tx_all_sessions, 14)
VX_REQ_CREATE(sessiongroup_set_tx_no_session, 15)
VX_REQ_CREATE(session_create, 16)
VX_REQ_CREATE(session_media_connect, 18)
VX_REQ_CREATE(session_media_disconnect, 19)
VX_REQ_CREATE(session_terminate, 21)
VX_REQ_CREATE(session_mute_local_speaker, 22)
VX_REQ_CREATE(session_set_local_speaker_volume, 23)
VX_REQ_CREATE(session_set_local_render_volume, 24)
VX_REQ_CREATE(session_channel_invite_user, 25)
VX_REQ_CREATE(session_set_participant_volume_for_me, 26)
VX_REQ_CREATE(session_set_participant_mute_for_me, 27)
VX_REQ_CREATE(session_set_3d_position, 28)
VX_REQ_CREATE(session_set_voice_font, 29)
VX_REQ_CREATE(account_channel_get_list, 33)
VX_REQ_CREATE(account_channel_add_acl, 53)
VX_REQ_CREATE(account_channel_remove_acl, 54)
VX_REQ_CREATE(account_channel_get_acl, 55)
VX_REQ_CREATE(channel_mute_user, 56)
VX_REQ_CREATE(channel_ban_user, 57)
VX_REQ_CREATE(channel_get_banned_users, 58)
VX_REQ_CREATE(channel_kick_user, 59)
VX_REQ_CREATE(channel_mute_all_users, 60)
VX_REQ_CREATE(connector_mute_local_mic, 61)
VX_REQ_CREATE(connector_mute_local_speaker, 62)
VX_REQ_CREATE(connector_set_local_mic_volume, 63)
VX_REQ_CREATE(connector_set_local_speaker_volume, 64)
VX_REQ_CREATE(connector_get_local_audio_info, 65)
VX_REQ_CREATE(account_buddy_set, 67)
VX_REQ_CREATE(account_buddy_delete, 68)
VX_REQ_CREATE(account_list_buddies_and_groups, 71)
VX_REQ_CREATE(session_send_message, 72)
VX_REQ_CREATE(account_set_presence, 73)
VX_REQ_CREATE(account_send_subscription_reply, 74)
VX_REQ_CREATE(session_send_notification, 75)
VX_REQ_CREATE(account_create_block_rule, 76)
VX_REQ_CREATE(account_delete_block_rule, 77)
VX_REQ_CREATE(account_list_block_rules, 78)
VX_REQ_CREATE(account_create_auto_accept_rule, 79)
VX_REQ_CREATE(account_delete_auto_accept_rule, 80)
VX_REQ_CREATE(account_list_auto_accept_rules, 81)
VX_REQ_CREATE(account_update_account, 82)
VX_REQ_CREATE(account_get_account, 83)
VX_REQ_CREATE(account_send_sms, 84)
VX_REQ_CREATE(aux_connectivity_info, 86)
VX_REQ_CREATE(aux_get_render_devices, 87)
VX_REQ_CREATE(aux_get_capture_devices, 88)
VX_REQ_CREATE(aux_set_render_device, 89)
VX_REQ_CREATE(aux_set_capture_device, 90)
VX_REQ_CREATE(aux_get_mic_level, 91)
VX_REQ_CREATE(aux_get_speaker_level, 92)
VX_REQ_CREATE(aux_set_mic_level, 93)
VX_REQ_CREATE(aux_set_speaker_level, 94)
VX_REQ_CREATE(aux_render_audio_start, 95)
VX_REQ_CREATE(aux_render_audio_stop, 96)
VX_REQ_CREATE(aux_capture_audio_start, 97)
VX_REQ_CREATE(aux_capture_audio_stop, 98)
VX_REQ_CREATE(aux_global_monitor_keyboard_mouse, 99)
VX_REQ_CREATE(aux_set_idle_timeout, 100)
VX_REQ_CREATE(aux_create_account, 101)
VX_REQ_CREATE(aux_reactivate_account, 102)
VX_REQ_CREATE(aux_deactivate_account, 103)
VX_REQ_CREATE(account_post_crash_dump, 104)
VX_REQ_CREATE(aux_reset_password, 105)
VX_REQ_CREATE(sessiongroup_set_session_3d_position, 106)
VX_REQ_CREATE(account_get_session_fonts, 107)
VX_REQ_CREATE(account_get_template_fonts, 108)
VX_REQ_CREATE(aux_start_buffer_capture, 109)
VX_REQ_CREATE(aux_play_audio_buffer, 110)
VX_REQ_CREATE(sessiongroup_control_recording, 111)
VX_REQ_CREATE(sessiongroup_control_playback, 112)
VX_REQ_CREATE(sessiongroup_set_playback_options, 113)
VX_REQ_CREATE(session_text_connect, 114)
VX_REQ_CREATE(session_text_disconnect, 115)
VX_REQ_CREATE(channel_set_lock_mode, 116)
VX_REQ_CREATE(aux_render_audio_modify, 117)
VX_REQ_CREATE(session_send_dtmf, 118)
VX_REQ_CREATE(aux_set_vad_properties, 120)
VX_REQ_CREATE(aux_get_vad_properties, 121)
VX_REQ_CREATE(sessiongroup_control_audio_injection, 124)
VX_REQ_CREATE(account_channel_change_owner, 125)
VX_REQ_CREATE(account_send_user_app_data, 128)
VX_REQ_CREATE(aux_diagnostic_state_dump, 129)
VX_REQ_CREATE(account_web_call, 130)
VX_REQ_CREATE(account_anonymous_login, 131)
VX_REQ_CREATE(account_authtoken_login, 132)
VX_REQ_CREATE(sessiongroup_get_stats, 133)
VX_REQ_CREATE(account_send_message, 134)
VX_REQ_CREATE(aux_notify_application_state_change, 135)
VX_REQ_CREATE(account_control_communications, 136)
VX_REQ_CREATE(session_archive_query, 137)
VX_REQ_CREATE(account_archive_query, 138)
VX_REQ_CREATE(session_transcription_control, 139)
VX_REQ_CREATE(aux_get_derumbler_properties, 140)
VX_REQ_CREATE(aux_set_derumbler_properties, 141)
VX_REQ_CREATE(session_chat_history_query, 142)
VX_REQ_CREATE(account_chat_history_query, 143)
VX_REQ_CREATE(account_chat_history_get_last_read, 144)
VX_REQ_CREATE(session_edit_message, 145)
VX_REQ_CREATE(account_edit_message, 146)
VX_REQ_CREATE(session_delete_message, 147)
VX_REQ_CREATE(account_delete_message, 148)
VX_REQ_CREATE(account_get_conversations, 149)
VX_REQ_CREATE(account_chat_history_set_marker, 150)
VX_REQ_CREATE(account_safe_voice_update_consent, 151)
VX_REQ_CREATE(account_safe_voice_get_consent, 152)
VX_REQ_CREATE(session_set_presence_custom_metadata, 153)
VX_REQ_CREATE(account_translation_control, 154)
VX_REQ_CREATE(account_translate_text, 155)

#define VX_STRUCT_PAIR(name) \
  int TRT_GUEST_ABI vx_##name##_create(void** out) { \
    return vx_struct_create_impl(out); \
  } \
  int TRT_GUEST_ABI vx_##name##_free(void* p) { \
    return vx_struct_free_impl(p); \
  }
#define VX_LIST_PAIR_LS(create_name, free_name) \
  int TRT_GUEST_ABI vx_##create_name(int size, void*** out) { \
    return vx_list_create_impl(size, out); \
  } \
  int TRT_GUEST_ABI vx_##free_name(void** list, int size) { \
    return vx_list_free_impl(list, size); \
  }
#define VX_LIST_PAIR_SL(create_name, free_name) \
  int TRT_GUEST_ABI vx_##create_name(int size, void*** out) { \
    return vx_list_create_impl(size, out); \
  } \
  int TRT_GUEST_ABI vx_##free_name(int size, void** list) { \
    return vx_list_free_impl(list, size); \
  }

VX_STRUCT_PAIR(state_buddy_contact)
VX_LIST_PAIR_LS(state_buddy_contact_list_create, state_buddy_contact_list_free)
VX_STRUCT_PAIR(state_buddy)
VX_LIST_PAIR_LS(state_buddy_list_create, state_buddy_list_free)
VX_STRUCT_PAIR(state_buddy_group)
VX_LIST_PAIR_LS(state_buddy_group_list_create, state_buddy_group_list_free)
VX_STRUCT_PAIR(participant)
VX_LIST_PAIR_LS(participant_list_create, participant_list_free)
VX_STRUCT_PAIR(state_participant)
VX_LIST_PAIR_LS(state_participant_list_create, state_participant_list_free)
VX_STRUCT_PAIR(state_session)
VX_LIST_PAIR_LS(state_session_list_create, state_session_list_free)
VX_STRUCT_PAIR(state_sessiongroup)
VX_LIST_PAIR_LS(state_sessiongroup_list_create, state_sessiongroup_list_free)
VX_STRUCT_PAIR(state_account)
VX_LIST_PAIR_LS(state_account_list_create, state_account_list_free)
VX_STRUCT_PAIR(state_connector)
VX_LIST_PAIR_LS(state_connector_list_create, state_connector_list_free)
VX_STRUCT_PAIR(channel)
VX_LIST_PAIR_LS(channel_list_create, channel_list_free)
VX_STRUCT_PAIR(voice_font)
VX_LIST_PAIR_LS(voice_font_list_create, voice_font_list_free)
VX_STRUCT_PAIR(block_rule)
VX_LIST_PAIR_LS(block_rules_create, block_rules_free)
VX_STRUCT_PAIR(auto_accept_rule)
VX_LIST_PAIR_LS(auto_accept_rules_create, auto_accept_rules_free)
VX_STRUCT_PAIR(user_channel)
VX_LIST_PAIR_LS(user_channels_create, user_channels_free)
int TRT_GUEST_ABI vx_connectivity_test_result_create(void** out, int tt) { (void)tt; return vx_struct_create_impl(out); }
int TRT_GUEST_ABI vx_connectivity_test_result_free(void* p) { return vx_struct_free_impl(p); }
VX_LIST_PAIR_LS(connectivity_test_results_create, connectivity_test_results_free)
VX_STRUCT_PAIR(account)
VX_STRUCT_PAIR(device)
VX_LIST_PAIR_LS(devices_create, devices_free)
VX_STRUCT_PAIR(buddy)
VX_LIST_PAIR_LS(buddy_list_create, buddy_list_free)
VX_STRUCT_PAIR(group)
VX_LIST_PAIR_LS(group_list_create, group_list_free)
VX_STRUCT_PAIR(name_value_pair)
VX_LIST_PAIR_LS(name_value_pairs_create, name_value_pairs_free)
VX_STRUCT_PAIR(conversation)
VX_LIST_PAIR_SL(conversation_list_create, conversation_list_free)
VX_STRUCT_PAIR(translated_text)
VX_LIST_PAIR_SL(translated_text_list_create, translated_text_list_free)

int TRT_GUEST_ABI vx_string_list_create(int size, char*** out) {
  return vx_list_create_impl(size, reinterpret_cast<void***>(out));
}
int TRT_GUEST_ABI vx_string_list_free(char** list) {
  // Size is not passed; free the array only. Elements are vx_strdup
  // strings the title owns through the list in the real SDK; leaking
  // them here is safer than guessing a count and freeing foreign memory.
  free(list);
  return kVxSuccess;
}
}  // extern "C"


// ==========================================================================
// PlayFab Core / Services (PlayFabCore.dll / PlayFabServices.dll) and the
// minimal GDK XAsync surface (xgameruntime.dll) titles use to observe it.
// ==========================================================================
namespace {

// Documented PlayFab / GDK HRESULTs.
constexpr int kS_OK = 0;
constexpr int kE_POINTER = static_cast<int>(0x80004003u);
constexpr int kE_ABORT = static_cast<int>(0x80004004u);
constexpr int kE_PENDING = static_cast<int>(0x8000000Au);
constexpr int kE_INVALIDARG = static_cast<int>(0x80070057u);
constexpr int kE_PF_CORE_NOT_INITIALIZED = static_cast<int>(0x89235400u);
constexpr int kE_PF_SERVICES_NOT_INITIALIZED = static_cast<int>(0x89235A00u);
constexpr int kE_PF_NOENTITYTOKEN = static_cast<int>(0x89235411u);
constexpr int kE_PF_NOT_AUTHENTICATED = static_cast<int>(0x8923546Bu);
constexpr int kE_PF_SERVICE_UNAVAILABLE = static_cast<int>(0x89235491u);
constexpr int kE_HC_NO_NETWORK = static_cast<int>(0x89235006u);
// PlayFab Multiplayer synchronous validation failures (documented).
constexpr int kE_PFM_NO_ENTITY_TOKEN = static_cast<int>(0x89236402u);
constexpr int kE_PFM_INVALID_ENTITY_KEY = static_cast<int>(0x89236404u);

std::atomic<bool> g_pf_core_initialized{false};
std::atomic<bool> g_pf_services_initialized{false};

// XAsyncBlock (GDK): queue, context, callback, internal[4 pointers].
// x64 layout is assumed for PlayFab/GDK titles. Our completion state
// lives in `internal`: [0..3] magic, [4..7] status HRESULT, [8] done,
// [9] cancelled. The callback fires exactly once, from a worker thread,
// like the real queue dispatch; XAsyncGetStatus observes the same state.
constexpr u32 k_async_magic = 0x50464153u;  // "PFAS"
constexpr size_t k_async_internal_off = 24;
std::mutex g_async_mu;

bool async_is_ours(void* block) {
  return block && get_u32(block, k_async_internal_off) == k_async_magic;
}

// Start an async operation that completes with `result`. Returns S_OK
// when the operation was queued (the failure is delivered async, the
// documented pattern for network/service failures).
int pf_async_start(void* block, int result) {
  if (!block) return kE_POINTER;
  void* callback = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_async_mu);
    memset(static_cast<u8*>(block) + k_async_internal_off, 0, 32);
    put_u32(block, k_async_internal_off, k_async_magic);
    put_i32(block, k_async_internal_off + 4, kE_PENDING);
    callback = get_ptr(block, 16, 8);
  }
  std::thread([block, result, callback]() {
    {
      std::lock_guard<std::mutex> lk(g_async_mu);
      if (!async_is_ours(block)) return;
      u8* internal = static_cast<u8*>(block) + k_async_internal_off;
      if (internal[9]) {  // cancelled before completion
        put_i32(block, k_async_internal_off + 4, kE_ABORT);
      } else {
        put_i32(block, k_async_internal_off + 4, result);
      }
      internal[8] = 1;  // done
    }
    if (callback) {
      auto fn = reinterpret_cast<void (TRT_GUEST_ABI*)(void*)>(callback);
      fn(block);
    }
  }).detach();
  return kS_OK;
}

int pf_async_status(void* block) {
  std::lock_guard<std::mutex> lk(g_async_mu);
  if (!async_is_ours(block)) return kE_INVALIDARG;
  const u8* internal = static_cast<const u8*>(block) + k_async_internal_off;
  if (!internal[8]) return kE_PENDING;
  return get_i32(block, k_async_internal_off + 4);
}

struct pf_service_config {
  u32 magic;
  std::atomic<int> refs;
  std::string endpoint;
  std::string title_id;
};
constexpr u32 k_pf_config_magic = 0x50464346u;  // "PFCF"
std::mutex g_pf_mu;
std::vector<pf_service_config*> g_pf_configs;

pf_service_config* pf_check_config(void* h) {
  if (!h) return nullptr;
  auto* c = static_cast<pf_service_config*>(h);
  return c->magic == k_pf_config_magic ? c : nullptr;
}

}  // namespace

extern "C" {

int TRT_GUEST_ABI XAsyncGetStatus(void* block, int wait) {
  if (!block) return kE_POINTER;
  // Bounded wait: our completions are always scheduled, so this returns
  // promptly; the cap only guards a block we did not start.
  for (int waited = 0;; waited += 2) {
    const int status = pf_async_status(block);
    if (status != kE_PENDING || !wait || waited >= 10000) return status;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

int TRT_GUEST_ABI XAsyncCancel(void* block) {
  if (!block) return kE_POINTER;
  std::lock_guard<std::mutex> lk(g_async_mu);
  if (!async_is_ours(block)) return kE_INVALIDARG;
  u8* internal = static_cast<u8*>(block) + k_async_internal_off;
  if (!internal[8]) internal[9] = 1;
  return kS_OK;
}

int TRT_GUEST_ABI PFInitialize(void* queue) {
  (void)queue;
  g_pf_core_initialized.store(true);
  trt_core_log("playfab: PFInitialize -> S_OK (offline; login will fail named)");
  return kS_OK;
}

int TRT_GUEST_ABI PFServicesInitialize(void* queue) {
  (void)queue;
  g_pf_core_initialized.store(true);  // documented: also initializes Core
  g_pf_services_initialized.store(true);
  return kS_OK;
}

int TRT_GUEST_ABI PFUninitializeAsync(void* async_block) {
  g_pf_core_initialized.store(false);
  return pf_async_start(async_block, kS_OK);
}

int TRT_GUEST_ABI PFServicesUninitializeAsync(void* async_block) {
  if (!g_pf_services_initialized.exchange(false))
    return pf_async_start(async_block, kE_PF_SERVICES_NOT_INITIALIZED);
  return pf_async_start(async_block, kS_OK);
}

int TRT_GUEST_ABI PFMemSetFunctions(void* hooks) {
  (void)hooks;  // accepted before init; our allocations stay host-side
  return kS_OK;
}

int TRT_GUEST_ABI PFServiceConfigCreateHandle(const char* endpoint,
                                              const char* title_id,
                                              void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (!g_pf_core_initialized.load()) return kE_PF_CORE_NOT_INITIALIZED;
  if (!endpoint || !endpoint[0] || !title_id || !title_id[0])
    return kE_INVALIDARG;
  auto* c = new pf_service_config();
  c->magic = k_pf_config_magic;
  c->refs.store(1);
  c->endpoint = endpoint;
  c->title_id = title_id;
  {
    std::lock_guard<std::mutex> lk(g_pf_mu);
    g_pf_configs.push_back(c);
  }
  *out = c;
  return kS_OK;
}

int TRT_GUEST_ABI PFServiceConfigDuplicateHandle(void* handle, void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  pf_service_config* c = pf_check_config(handle);
  if (!c) return kE_INVALIDARG;
  c->refs.fetch_add(1);
  *out = c;
  return kS_OK;
}

int TRT_GUEST_ABI PFServiceConfigCloseHandle(void* handle) {
  pf_service_config* c = pf_check_config(handle);
  if (!c) return kE_INVALIDARG;
  if (c->refs.fetch_sub(1) == 1) {
    std::lock_guard<std::mutex> lk(g_pf_mu);
    for (size_t i = 0; i < g_pf_configs.size(); ++i) {
      if (g_pf_configs[i] == c) {
        g_pf_configs.erase(g_pf_configs.begin() + static_cast<long>(i));
        break;
      }
    }
    c->magic = 0;
    delete c;
  }
  return kS_OK;
}

// No PFEntityHandle can exist offline (login never succeeds), so every
// entity-handle entry point fails named instead of dereferencing or
// inventing an identity.
int TRT_GUEST_ABI PFEntityDuplicateHandle(void* handle, void** out) {
  (void)handle;
  if (out) *out = nullptr;
  return kE_PF_NOT_AUTHENTICATED;
}
int TRT_GUEST_ABI PFEntityCloseHandle(void* handle) {
  (void)handle;
  return kS_OK;  // closing nothing is a no-op teardown
}
int TRT_GUEST_ABI PFEntityGetEntityKey(void* handle, void* key_out) {
  (void)handle;
  if (key_out) memset(key_out, 0, 16);  // PFEntityKey{id,type} = NULL,NULL
  return kE_PF_NOT_AUTHENTICATED;
}
int TRT_GUEST_ABI PFEntityGetEntityTokenAsync(void* handle, void* async_block) {
  (void)handle;
  if (!g_pf_core_initialized.load()) return kE_PF_CORE_NOT_INITIALIZED;
  return pf_async_start(async_block, kE_PF_NOENTITYTOKEN);
}
int TRT_GUEST_ABI PFEntityGetEntityTokenGetResultSize(void* async_block,
                                                      size_t* size_out) {
  if (size_out) *size_out = 0;
  const int status = pf_async_status(async_block);
  return status == kE_PENDING ? status : kE_PF_NOENTITYTOKEN;
}
int TRT_GUEST_ABI PFEntityGetEntityTokenGetResult(void* async_block,
                                                  size_t buffer_size,
                                                  void* buffer,
                                                  const void** result_out,
                                                  size_t* used_out) {
  (void)buffer_size; (void)buffer;
  if (result_out) *result_out = nullptr;
  if (used_out) *used_out = 0;
  const int status = pf_async_status(async_block);
  return status == kE_PENDING ? status : kE_PF_NOENTITYTOKEN;
}

}  // extern "C"

namespace {

// Shared login shape: validate synchronously like the real SDK, then
// complete asynchronously with the network-failure HRESULT. The result
// getters mirror that failure and never produce an entity handle.
int pf_login_async(void* config, const void* request, void* async_block) {
  if (!g_pf_core_initialized.load()) return kE_PF_CORE_NOT_INITIALIZED;
  if (!pf_check_config(config)) return kE_INVALIDARG;
  if (!request) return kE_POINTER;
  trt_core_log("playfab: login -> async E_HC_NO_NETWORK (offline)");
  return pf_async_start(async_block, kE_HC_NO_NETWORK);
}
int pf_login_get_result_size(void* async_block, size_t* size_out) {
  if (size_out) *size_out = 0;
  const int status = pf_async_status(async_block);
  return status == kE_PENDING ? status : kE_HC_NO_NETWORK;
}
int pf_login_get_result(void* async_block, void** entity_out,
                        size_t buffer_size, void* buffer,
                        const void** result_out, size_t* used_out) {
  (void)buffer_size; (void)buffer;
  if (entity_out) *entity_out = nullptr;
  if (result_out) *result_out = nullptr;
  if (used_out) *used_out = 0;
  const int status = pf_async_status(async_block);
  return status == kE_PENDING ? status : kE_HC_NO_NETWORK;
}

}  // namespace

extern "C" {

#define PF_LOGIN_TRIPLE(name)                                              \
  int TRT_GUEST_ABI PFAuthenticationLoginWith##name##Async(                \
      void* config, const void* request, void* async_block) {              \
    return pf_login_async(config, request, async_block);                   \
  }                                                                        \
  int TRT_GUEST_ABI PFAuthenticationLoginWith##name##GetResultSize(        \
      void* async_block, size_t* size_out) {                               \
    return pf_login_get_result_size(async_block, size_out);                \
  }                                                                        \
  int TRT_GUEST_ABI PFAuthenticationLoginWith##name##GetResult(            \
      void* async_block, void** entity_out, size_t buffer_size,            \
      void* buffer, const void** result_out, size_t* used_out) {           \
    return pf_login_get_result(async_block, entity_out, buffer_size,       \
                               buffer, result_out, used_out);              \
  }

PF_LOGIN_TRIPLE(CustomID)
PF_LOGIN_TRIPLE(XUser)
PF_LOGIN_TRIPLE(Steam)
PF_LOGIN_TRIPLE(Apple)
PF_LOGIN_TRIPLE(Google)
PF_LOGIN_TRIPLE(Facebook)
PF_LOGIN_TRIPLE(Nintendo)
PF_LOGIN_TRIPLE(PlayStation)
PF_LOGIN_TRIPLE(OpenIdConnect)
PF_LOGIN_TRIPLE(EmailAddress)
PF_LOGIN_TRIPLE(AndroidDeviceID)
PF_LOGIN_TRIPLE(IOSDeviceID)

// Server logins take a secret key; it is never read, stored or logged.
#define PF_SERVER_LOGIN_TRIPLE(name)                                       \
  int TRT_GUEST_ABI PFAuthenticationServerLoginWith##name##Async(          \
      void* config, const char* secret_key, const void* request,           \
      void* async_block) {                                                 \
    (void)secret_key;                                                      \
    return pf_login_async(config, request, async_block);                   \
  }                                                                        \
  int TRT_GUEST_ABI PFAuthenticationServerLoginWith##name##GetResultSize(  \
      void* async_block, size_t* size_out) {                               \
    return pf_login_get_result_size(async_block, size_out);                \
  }                                                                        \
  int TRT_GUEST_ABI PFAuthenticationServerLoginWith##name##GetResult(      \
      void* async_block, void** entity_out, size_t buffer_size,            \
      void* buffer, const void** result_out, size_t* used_out) {           \
    return pf_login_get_result(async_block, entity_out, buffer_size,       \
                               buffer, result_out, used_out);              \
  }

PF_SERVER_LOGIN_TRIPLE(CustomID)
PF_SERVER_LOGIN_TRIPLE(ServerCustomId)

}  // extern "C"

// ==========================================================================
// PlayFab Multiplayer (PlayFabMultiplayer.dll): lobby + matchmaking.
// ==========================================================================
namespace {

struct pf_lobby {
  u32 magic;
  void* custom_context;
  bool joined;  // never true offline; kept explicit so getters stay honest
};
constexpr u32 k_pf_lobby_magic = 0x50464C42u;  // "PFLB"

struct pf_multiplayer {
  u32 magic;
  std::string title_id;
  // Entity keys a token was presented for. The token value itself is
  // not stored: presence only gates the documented synchronous
  // validation, the operation still fails on the missing service route.
  std::vector<std::pair<std::string, std::string>> token_entities;
  std::vector<void*> lobby_changes;       // queued state-change payloads
  std::vector<void*> processing_changes;  // handed out, awaiting Finish
  std::vector<pf_lobby*> lobbies;
};
constexpr u32 k_pf_mp_magic = 0x50464D50u;  // "PFMP"
std::mutex g_pfm_mu;
std::vector<pf_multiplayer*> g_pfm_instances;

pf_multiplayer* pfm_check(void* h) {
  if (!h) return nullptr;
  auto* m = static_cast<pf_multiplayer*>(h);
  return m->magic == k_pf_mp_magic ? m : nullptr;
}
pf_lobby* pf_lobby_check(void* h) {
  if (!h) return nullptr;
  auto* l = static_cast<pf_lobby*>(h);
  return l->magic == k_pf_lobby_magic ? l : nullptr;
}

// PFEntityKey { const char* id; const char* type; } (x64 layout).
bool pf_entity_key_read(const void* key, std::string* id, std::string* type) {
  if (!key) return false;
  const char* id_s = static_cast<const char*>(get_ptr(key, 0, 8));
  const char* type_s = static_cast<const char*>(get_ptr(key, 8, 8));
  if (!id_s || !id_s[0] || !type_s || !type_s[0]) return false;
  if (id) *id = id_s;
  if (type) *type = type_s;
  return true;
}

bool pfm_has_token(pf_multiplayer* m, const std::string& id,
                   const std::string& type) {
  for (const auto& e : m->token_entities) {
    if (e.first == id && e.second == type) return true;
  }
  return false;
}

// PFLobby*CompletedStateChange layout used here, following the
// documented member order pattern of the completed-change structs:
// { PFLobbyStateChange base{stateChangeType}; HRESULT result;
//   void* asyncContext; PFLobbyHandle lobby; }
void pfm_queue_lobby_completed(pf_multiplayer* m, u32 change_type, int result,
                               void* async_context, pf_lobby* lobby) {
  void* p = alloc_payload(64);
  if (!p) return;
  put_u32(p, 0, change_type);
  put_i32(p, 4, result);
  put_ptr(p, 8, async_context, 8);
  put_ptr(p, 16, lobby, 8);
  std::lock_guard<std::mutex> lk(g_pfm_mu);
  m->lobby_changes.push_back(p);
}

pf_lobby* pfm_new_lobby(pf_multiplayer* m) {
  auto* lobby = new pf_lobby();
  lobby->magic = k_pf_lobby_magic;
  lobby->custom_context = nullptr;
  lobby->joined = false;
  std::lock_guard<std::mutex> lk(g_pfm_mu);
  m->lobbies.push_back(lobby);
  return lobby;
}

// Shared create/join validation + async failure delivery. change_type:
// CreateAndJoinLobbyCompleted=0, JoinLobbyCompleted=1 (documented).
int pfm_lobby_op(void* handle, const void* entity_key,
                 const void* config_a, const void* config_b,
                 void* async_context, void** lobby_out, u32 change_type) {
  if (lobby_out) *lobby_out = nullptr;
  pf_multiplayer* m = pfm_check(handle);
  if (!m) return kE_INVALIDARG;
  if (!entity_key || !config_a || !config_b) return kE_POINTER;
  std::string id, type;
  if (!pf_entity_key_read(entity_key, &id, &type))
    return kE_PFM_INVALID_ENTITY_KEY;
  {
    std::lock_guard<std::mutex> lk(g_pfm_mu);
    if (!pfm_has_token(m, id, type)) return kE_PFM_NO_ENTITY_TOKEN;
  }
  pf_lobby* lobby = pfm_new_lobby(m);
  if (lobby_out) *lobby_out = lobby;
  trt_core_log("playfab-mp: lobby op -> async E_HC_NO_NETWORK (offline)");
  pfm_queue_lobby_completed(m, change_type, kE_HC_NO_NETWORK, async_context,
                            lobby);
  return kS_OK;  // operation started; failure arrives as state change
}

}  // namespace

extern "C" {

int TRT_GUEST_ABI PFMultiplayerInitialize(const void* config_or_title,
                                          void** handle_out) {
  if (!handle_out) return kE_POINTER;
  *handle_out = nullptr;
  if (!config_or_title) return kE_POINTER;
  auto* m = new pf_multiplayer();
  m->magic = k_pf_mp_magic;
  {
    std::lock_guard<std::mutex> lk(g_pfm_mu);
    g_pfm_instances.push_back(m);
  }
  *handle_out = m;
  trt_core_log("playfab-mp: PFMultiplayerInitialize -> S_OK (offline)");
  return kS_OK;
}

int TRT_GUEST_ABI PFMultiplayerUninitialize(void* handle) {
  pf_multiplayer* m = pfm_check(handle);
  if (!m) return kE_INVALIDARG;
  {
    std::lock_guard<std::mutex> lk(g_pfm_mu);
    for (size_t i = 0; i < g_pfm_instances.size(); ++i) {
      if (g_pfm_instances[i] == m) {
        g_pfm_instances.erase(g_pfm_instances.begin() +
                              static_cast<long>(i));
        break;
      }
    }
  }
  for (void* p : m->lobby_changes) free_payload(p);
  for (void* p : m->processing_changes) free_payload(p);
  for (pf_lobby* lobby : m->lobbies) {
    lobby->magic = 0;
    delete lobby;
  }
  m->magic = 0;
  delete m;
  return kS_OK;
}

int TRT_GUEST_ABI PFMultiplayerSetEntityToken(void* handle,
                                              const void* entity_key,
                                              const char* token) {
  pf_multiplayer* m = pfm_check(handle);
  if (!m) return kE_INVALIDARG;
  std::string id, type;
  if (!pf_entity_key_read(entity_key, &id, &type))
    return kE_PFM_INVALID_ENTITY_KEY;
  if (!token || !token[0]) return kE_INVALIDARG;
  std::lock_guard<std::mutex> lk(g_pfm_mu);
  if (!pfm_has_token(m, id, type)) m->token_entities.emplace_back(id, type);
  return kS_OK;
}

int TRT_GUEST_ABI PFMultiplayerCreateAndJoinLobby(
    void* handle, const void* creator, const void* create_config,
    const void* join_config, void* async_context, void** lobby_out) {
  return pfm_lobby_op(handle, creator, create_config, join_config,
                      async_context, lobby_out, 0);
}

int TRT_GUEST_ABI PFMultiplayerJoinLobby(void* handle, const void* new_member,
                                         const char* connection_string,
                                         const void* join_config,
                                         void* async_context,
                                         void** lobby_out) {
  if (!connection_string) {
    if (lobby_out) *lobby_out = nullptr;
    return kE_POINTER;
  }
  return pfm_lobby_op(handle, new_member, connection_string, join_config,
                      async_context, lobby_out, 1);
}

// WithEntityHandle variants: no entity handle can exist offline, so
// these fail at the same validation the real SDK applies to a closed
// handle, before any state change is queued.
int TRT_GUEST_ABI PFMultiplayerCreateAndJoinLobbyWithEntityHandle(
    void* handle, void* entity_handle, const void* create_config,
    const void* join_config, void* async_context, void** lobby_out) {
  (void)entity_handle; (void)create_config; (void)join_config;
  (void)async_context;
  if (lobby_out) *lobby_out = nullptr;
  if (!pfm_check(handle)) return kE_INVALIDARG;
  return kE_PF_NOT_AUTHENTICATED;
}

int TRT_GUEST_ABI PFMultiplayerJoinLobbyWithEntityHandle(
    void* handle, void* entity_handle, const char* connection_string,
    const void* join_config, void* async_context, void** lobby_out) {
  (void)entity_handle; (void)connection_string; (void)join_config;
  (void)async_context;
  if (lobby_out) *lobby_out = nullptr;
  if (!pfm_check(handle)) return kE_INVALIDARG;
  return kE_PF_NOT_AUTHENTICATED;
}

int TRT_GUEST_ABI PFMultiplayerFindLobbies(void* handle,
                                           const void* searching_entity,
                                           const void* search_config,
                                           void* async_context) {
  (void)async_context;
  pf_multiplayer* m = pfm_check(handle);
  if (!m) return kE_INVALIDARG;
  if (!searching_entity || !search_config) return kE_POINTER;
  std::string id, type;
  if (!pf_entity_key_read(searching_entity, &id, &type))
    return kE_PFM_INVALID_ENTITY_KEY;
  {
    std::lock_guard<std::mutex> lk(g_pfm_mu);
    if (!pfm_has_token(m, id, type)) return kE_PFM_NO_ENTITY_TOKEN;
  }
  // Parked async layout: fail synchronously named rather than guess the
  // FindLobbiesCompleted enum/struct. Titles handle a sync failure.
  return kE_HC_NO_NETWORK;
}

int TRT_GUEST_ABI PFMultiplayerStartProcessingLobbyStateChanges(
    void* handle, u32* count_out, const void* const** changes_out) {
  if (!count_out || !changes_out) return kE_POINTER;
  *count_out = 0;
  *changes_out = nullptr;
  pf_multiplayer* m = pfm_check(handle);
  if (!m) return kE_INVALIDARG;
  std::lock_guard<std::mutex> lk(g_pfm_mu);
  if (m->lobby_changes.empty()) return kS_OK;
  m->processing_changes = m->lobby_changes;
  m->lobby_changes.clear();
  *count_out = static_cast<u32>(m->processing_changes.size());
  *changes_out = reinterpret_cast<const void* const*>(m->processing_changes.data());
  return kS_OK;
}

int TRT_GUEST_ABI PFMultiplayerFinishProcessingLobbyStateChanges(
    void* handle, u32 count, const void* const* changes) {
  (void)count; (void)changes;
  pf_multiplayer* m = pfm_check(handle);
  if (!m) return kE_INVALIDARG;
  std::vector<void*> done;
  {
    std::lock_guard<std::mutex> lk(g_pfm_mu);
    done.swap(m->processing_changes);
  }
  for (void* p : done) free_payload(p);
  return kS_OK;
}

int TRT_GUEST_ABI PFMultiplayerStartProcessingMatchmakingStateChanges(
    void* handle, u32* count_out, const void* const** changes_out) {
  if (!count_out || !changes_out) return kE_POINTER;
  *count_out = 0;
  *changes_out = nullptr;
  if (!pfm_check(handle)) return kE_INVALIDARG;
  return kS_OK;  // no ticket ever starts, so no state changes exist
}

int TRT_GUEST_ABI PFMultiplayerFinishProcessingMatchmakingStateChanges(
    void* handle, u32 count, const void* const* changes) {
  (void)count; (void)changes;
  if (!pfm_check(handle)) return kE_INVALIDARG;
  return kS_OK;
}

int TRT_GUEST_ABI PFMultiplayerCreateMatchmakingTicket(
    void* handle, const void* creator, const void* config,
    void* async_context, void** ticket_out) {
  (void)async_context;
  if (ticket_out) *ticket_out = nullptr;
  pf_multiplayer* m = pfm_check(handle);
  if (!m) return kE_INVALIDARG;
  if (!creator || !config) return kE_POINTER;
  std::string id, type;
  if (!pf_entity_key_read(creator, &id, &type))
    return kE_PFM_INVALID_ENTITY_KEY;
  {
    std::lock_guard<std::mutex> lk(g_pfm_mu);
    if (!pfm_has_token(m, id, type)) return kE_PFM_NO_ENTITY_TOKEN;
  }
  return kE_HC_NO_NETWORK;  // sync named failure; no ticket invented
}

int TRT_GUEST_ABI PFMultiplayerCancelMatchmakingTicket(void* handle,
                                                       void* ticket,
                                                       void* async_context) {
  (void)ticket; (void)async_context;
  if (!pfm_check(handle)) return kE_INVALIDARG;
  return kE_HC_NO_NETWORK;
}

const char* TRT_GUEST_ABI PFMultiplayerGetErrorMessage(int error) {
  switch (error) {
    case kS_OK: return "S_OK";
    case kE_HC_NO_NETWORK: return "E_HC_NO_NETWORK (offline)";
    case kE_PFM_NO_ENTITY_TOKEN: return "no entity token set for entity";
    case kE_PFM_INVALID_ENTITY_KEY: return "invalid entity key";
    case kE_PF_NOT_AUTHENTICATED: return "E_PF_NOT_AUTHENTICATED";
    case kE_PF_SERVICE_UNAVAILABLE: return "E_PF_SERVICE_UNAVAILABLE";
    case kE_INVALIDARG: return "E_INVALIDARG";
    case kE_POINTER: return "E_POINTER";
    default: return "unknown PlayFab Multiplayer error";
  }
}

// ---- PFLobby object queries (a lobby here never joined) ----
int TRT_GUEST_ABI PFLobbyLeave(void* lobby, const void* local_user,
                               void* async_context) {
  (void)local_user; (void)async_context;
  if (!pf_lobby_check(lobby)) return kE_INVALIDARG;
  return kS_OK;  // local teardown of a never-joined lobby; no state change
}
int TRT_GUEST_ABI PFLobbyGetConnectionString(void* lobby, const char** out) {
  if (out) *out = nullptr;
  if (!pf_lobby_check(lobby)) return kE_INVALIDARG;
  return kE_HC_NO_NETWORK;  // no connection string exists to hand out
}
int TRT_GUEST_ABI PFLobbyGetLobbyId(void* lobby, const char** out) {
  if (out) *out = nullptr;
  if (!pf_lobby_check(lobby)) return kE_INVALIDARG;
  return kE_HC_NO_NETWORK;
}
int TRT_GUEST_ABI PFLobbyGetMembers(void* lobby, u32* count_out,
                                    const void** members_out) {
  if (count_out) *count_out = 0;
  if (members_out) *members_out = nullptr;
  if (!pf_lobby_check(lobby)) return kE_INVALIDARG;
  return kS_OK;  // truthfully empty: nobody ever joined
}
int TRT_GUEST_ABI PFLobbySetCustomContext(void* lobby, void* context) {
  pf_lobby* l = pf_lobby_check(lobby);
  if (!l) return kE_INVALIDARG;
  l->custom_context = context;
  return kS_OK;
}
int TRT_GUEST_ABI PFLobbyGetCustomContext(void* lobby, void** context_out) {
  pf_lobby* l = pf_lobby_check(lobby);
  if (!l) return kE_INVALIDARG;
  if (context_out) *context_out = l->custom_context;
  return kS_OK;
}

}  // extern "C"

// ==========================================================================
// PlayFab Party (Party.dll): PartyManager surface, x64 mangled names.
// PartyError is a uint32_t; success is 0. Documented codes used below:
// 4 invalid argument, 11 invalid state, 34 entity ID not provided,
// 58 network interface not ready.
// ==========================================================================
namespace {

constexpr unsigned kPartySuccess = 0;
constexpr unsigned kPartyInvalidArgument = 4;
constexpr unsigned kPartyInvalidState = 11;
constexpr unsigned kPartyEntityIdNotProvided = 34;
constexpr unsigned kPartyNetworkNotReady = 58;

struct party_manager {
  u32 magic;
  bool initialized;
};
constexpr u32 k_party_magic = 0x50415254u;  // "PART"
party_manager g_party_manager{k_party_magic, false};
std::mutex g_party_mu;

bool party_check(void* self) {
  return self == &g_party_manager && g_party_manager.magic == k_party_magic;
}

}  // namespace

extern "C" {

void* TRT_GUEST_ABI party_GetSingleton(void) { return &g_party_manager; }

unsigned TRT_GUEST_ABI party_Initialize_title(void* self, const char* title_id) {
  if (!party_check(self)) return kPartyInvalidState;
  if (!title_id || !title_id[0]) return kPartyInvalidArgument;
  std::lock_guard<std::mutex> lk(g_party_mu);
  if (g_party_manager.initialized) return kPartyInvalidState;
  g_party_manager.initialized = true;
  trt_core_log("party: PartyManager::Initialize -> success (offline)");
  return kPartySuccess;
}

unsigned TRT_GUEST_ABI party_Initialize_config(void* self, const void* config) {
  if (!party_check(self)) return kPartyInvalidState;
  if (!config) return kPartyInvalidArgument;
  std::lock_guard<std::mutex> lk(g_party_mu);
  if (g_party_manager.initialized) return kPartyInvalidState;
  g_party_manager.initialized = true;
  trt_core_log("party: PartyManager::Initialize(config) -> success (offline)");
  return kPartySuccess;
}

void TRT_GUEST_ABI party_Cleanup(void* self) {
  if (!party_check(self)) return;
  std::lock_guard<std::mutex> lk(g_party_mu);
  g_party_manager.initialized = false;
}

unsigned TRT_GUEST_ABI party_GetErrorMessage(unsigned error,
                                            const char** message_out) {
  if (!message_out) return kPartyInvalidArgument;
  switch (error) {
    case kPartySuccess: *message_out = "success"; break;
    case kPartyInvalidArgument: *message_out = "invalid argument"; break;
    case kPartyInvalidState: *message_out = "invalid state"; break;
    case kPartyEntityIdNotProvided:
      *message_out = "PlayFab entity ID not provided (offline: no login)";
      break;
    case kPartyNetworkNotReady:
      *message_out = "network interface not ready (offline)";
      break;
    default: *message_out = "unknown Party error"; break;
  }
  return kPartySuccess;
}

// No entity token can exist offline, so local-user creation is where
// Party titles learn the truth, synchronously and named.
unsigned TRT_GUEST_ABI party_CreateLocalUser_v1(void* self,
                                                const char* entity_id,
                                                const char* entity_token,
                                                void** user_out) {
  (void)entity_token;  // never stored or logged
  if (user_out) *user_out = nullptr;
  if (!party_check(self) || !g_party_manager.initialized)
    return kPartyInvalidState;
  if (!entity_id || !entity_id[0]) return kPartyInvalidArgument;
  return kPartyEntityIdNotProvided;
}

unsigned TRT_GUEST_ABI party_CreateLocalUser_v2(void* self,
                                                void* entity_handle,
                                                void** user_out) {
  (void)entity_handle;
  if (user_out) *user_out = nullptr;
  if (!party_check(self) || !g_party_manager.initialized)
    return kPartyInvalidState;
  return kPartyEntityIdNotProvided;
}

unsigned TRT_GUEST_ABI party_DestroyLocalUser(void* self, void* user,
                                              void* async_identifier) {
  (void)async_identifier;
  if (!party_check(self)) return kPartyInvalidState;
  if (!user) return kPartyInvalidArgument;
  return kPartyInvalidState;  // no local user was ever created
}

unsigned TRT_GUEST_ABI party_GetLocalUsers(void* self, u32* count_out,
                                           void** users_out) {
  if (!party_check(self)) return kPartyInvalidState;
  if (count_out) *count_out = 0;
  if (users_out) *users_out = nullptr;
  return kPartySuccess;
}

unsigned TRT_GUEST_ABI party_GetLocalDevice(void* self, void** device_out) {
  if (device_out) *device_out = nullptr;
  if (!party_check(self) || !g_party_manager.initialized)
    return kPartyInvalidState;
  return kPartyNetworkNotReady;  // device/chat graph parked offline
}

unsigned TRT_GUEST_ABI party_CreateNewNetwork(
    void* self, const void* local_user, const void* network_config,
    u32 region_count, const void* regions, const void* invitation_config,
    void* async_identifier, void* network_descriptor,
    char* applied_invitation_id) {
  (void)region_count; (void)regions; (void)invitation_config;
  (void)async_identifier; (void)network_descriptor;
  (void)applied_invitation_id;
  if (!party_check(self) || !g_party_manager.initialized)
    return kPartyInvalidState;
  if (!local_user || !network_config) return kPartyInvalidArgument;
  return kPartyNetworkNotReady;  // no relay allocation offline
}

unsigned TRT_GUEST_ABI party_ConnectToNetwork(void* self,
                                              const void* descriptor,
                                              void* async_identifier,
                                              void** network_out) {
  (void)async_identifier;
  if (network_out) *network_out = nullptr;
  if (!party_check(self) || !g_party_manager.initialized)
    return kPartyInvalidState;
  if (!descriptor) return kPartyInvalidArgument;
  return kPartyNetworkNotReady;
}

unsigned TRT_GUEST_ABI party_StartProcessingStateChanges(
    void* self, u32* count_out, const void* const** changes_out) {
  if (!party_check(self)) return kPartyInvalidState;
  if (count_out) *count_out = 0;
  if (changes_out) *changes_out = nullptr;
  return kPartySuccess;  // no async op ever starts, so none completes
}

unsigned TRT_GUEST_ABI party_FinishProcessingStateChanges(
    void* self, u32 count, const void* const* changes) {
  (void)count; (void)changes;
  if (!party_check(self)) return kPartyInvalidState;
  return kPartySuccess;
}

unsigned TRT_GUEST_ABI party_SerializeNetworkDescriptor(
    const void* descriptor, char* out, u32* out_size) {
  (void)descriptor;
  if (out && out_size && *out_size > 0) out[0] = '\0';
  if (out_size) *out_size = 0;
  return kPartyInvalidArgument;  // no descriptor was ever issued
}

unsigned TRT_GUEST_ABI party_DeserializeNetworkDescriptor(
    const char* serialized, void* descriptor_out) {
  (void)serialized; (void)descriptor_out;
  return kPartyNetworkNotReady;
}

}  // extern "C"

// ---- Export tables + registration ----
namespace {
static const trt_named_fn k_vivox_fns[] = {
  {"vx_get_default_config3", (void*)&vx_get_default_config3},
  {"vx_initialize3", (void*)&vx_initialize3},
  {"vx_initialize", (void*)&vx_initialize},
  {"vx_uninitialize", (void*)&vx_uninitialize},
  {"vx_is_initialized", (void*)&vx_is_initialized},
  {"vx_get_message", (void*)&vx_get_message},
  {"vx_wait_for_message", (void*)&vx_wait_for_message},
  {"vx_destroy_message", (void*)&vx_destroy_message},
  {"vx_issue_request3", (void*)&vx_issue_request3},
  {"vx_issue_request2", (void*)&vx_issue_request2},
  {"vx_issue_request", (void*)&vx_issue_request},
  {"vx_register_message_notification_handler", (void*)&vx_register_message_notification_handler},
  {"vx_unregister_message_notification_handler", (void*)&vx_unregister_message_notification_handler},
  {"vx_get_error_string", (void*)&vx_get_error_string},
  {"vx_get_sdk_version_info", (void*)&vx_get_sdk_version_info},
  {"vx_get_sdk_version_info_ex", (void*)&vx_get_sdk_version_info_ex},
  {"vx_get_request_type_string", (void*)&vx_get_request_type_string},
  {"vx_get_response_type_string", (void*)&vx_get_response_type_string},
  {"vx_get_event_type_string", (void*)&vx_get_event_type_string},
  {"vx_get_login_state_string", (void*)&vx_get_login_state_string},
  {"vx_get_connection_state_string", (void*)&vx_get_connection_state_string},
  {"vx_get_log_level_string", (void*)&vx_get_log_level_string},
  {"vx_get_time_ms", (void*)&vx_get_time_ms},
  {"vx_get_time_milli_seconds", (void*)&vx_get_time_milli_seconds},
  {"vx_get_time_micro_seconds", (void*)&vx_get_time_micro_seconds},
  {"vx_sleep_milli_seconds", (void*)&vx_sleep_milli_seconds},
  {"vx_strdup", (void*)&vx_strdup},
  {"vx_free", (void*)&vx_free},
  {"vx_allocate", (void*)&vx_allocate},
  {"vx_calloc", (void*)&vx_calloc},
  {"vx_reallocate", (void*)&vx_reallocate},
  {"vx_unallocate", (void*)&vx_unallocate},
  {"vx_allocate_aligned", (void*)&vx_allocate_aligned},
  {"vx_unallocate_aligned", (void*)&vx_unallocate_aligned},
  {"vx_set_force_pooled_allocator", (void*)&vx_set_force_pooled_allocator},
  {"vx_cookie_create", (void*)&vx_cookie_create},
  {"vx_cookie_free", (void*)&vx_cookie_free},
  {"vx_get_available_codecs_mask", (void*)&vx_get_available_codecs_mask},
  {"vx_get_default_codecs_mask", (void*)&vx_get_default_codecs_mask},
  {"vx_opus_set_bit_rate", (void*)&vx_opus_set_bit_rate},
  {"vx_opus_get_bit_rate", (void*)&vx_opus_get_bit_rate},
  {"vx_opus_set_complexity", (void*)&vx_opus_set_complexity},
  {"vx_opus_get_complexity", (void*)&vx_opus_get_complexity},
  {"vx_opus_set_vbr_mode", (void*)&vx_opus_set_vbr_mode},
  {"vx_opus_get_vbr_mode", (void*)&vx_opus_get_vbr_mode},
  {"vx_opus_set_bandwidth", (void*)&vx_opus_set_bandwidth},
  {"vx_opus_get_bandwidth", (void*)&vx_opus_get_bandwidth},
  {"vx_get_int_var", (void*)&vx_get_int_var},
  {"vx_set_int_var", (void*)&vx_set_int_var},
  {"vx_on_application_exit", (void*)&vx_on_application_exit},
  {"vx_get_crash_dump_count", (void*)&vx_get_crash_dump_count},
  {"vx_set_crash_dump_generation_enabled", (void*)&vx_set_crash_dump_generation_enabled},
  {"vx_get_crash_dump_generation", (void*)&vx_get_crash_dump_generation},
  {"vx_read_crash_dump", (void*)&vx_read_crash_dump},
  {"vx_get_crash_dump_timestamp", (void*)&vx_get_crash_dump_timestamp},
  {"vx_delete_crash_dump", (void*)&vx_delete_crash_dump},
  {"vx_register_logging_initialization", (void*)&vx_register_logging_initialization},
  {"vx_unregister_logging_handler", (void*)&vx_unregister_logging_handler},
  {"vx_get_log_file_path", (void*)&vx_get_log_file_path},
  {"vx_set_message_rate_params", (void*)&vx_set_message_rate_params},
  {"vx_set_default_message_rate_params", (void*)&vx_set_default_message_rate_params},
  {"vx_android_set_mic_mute", (void*)&vx_android_set_mic_mute},
  {"vx_set_out_of_process_server_address", (void*)&vx_set_out_of_process_server_address},
  {"vx_create_account", (void*)&vx_create_account},
  {"vx_debug_call", (void*)&vx_debug_call},
  {"vx_get_system_stats", (void*)&vx_get_system_stats},
  {"vx_debug_generate_token", (void*)&vx_debug_generate_token},
  {"vx_get_http", (void*)&vx_get_http},
  {"vx_free_http", (void*)&vx_free_http},
  {"vx_apply_font_to_file", (void*)&vx_apply_font_to_file},
  {"vx_apply_font_to_file_return_energy_ratio", (void*)&vx_apply_font_to_file_return_energy_ratio},
  {"vx_apply_font_to_vxz_file_return_energy_ratio", (void*)&vx_apply_font_to_vxz_file_return_energy_ratio},
  {"vx_copy_audioBuffer", (void*)&vx_copy_audioBuffer},
  {"vx_get_audioBuffer_duration", (void*)&vx_get_audioBuffer_duration},
  {"vx_get_audioBuffer_sample_rate", (void*)&vx_get_audioBuffer_sample_rate},
  {"vx_free_audioBuffer", (void*)&vx_free_audioBuffer},
  {"vx_export_audioBuffer_to_pcm", (void*)&vx_export_audioBuffer_to_pcm},
  {"vx_export_audioBuffer_to_wav_file", (void*)&vx_export_audioBuffer_to_wav_file},
  {"vx_export_audioBuffer_to_memory", (void*)&vx_export_audioBuffer_to_memory},
  {"vx_request_to_xml", (void*)&vx_request_to_xml},
  {"vx_response_to_xml", (void*)&vx_response_to_xml},
  {"vx_event_to_xml", (void*)&vx_event_to_xml},
  {"vx_xml_to_request", (void*)&vx_xml_to_request},
  {"vx_xml_to_response", (void*)&vx_xml_to_response},
  {"vx_xml_to_event", (void*)&vx_xml_to_event},
  {"vx_get_message_type", (void*)&vx_get_message_type},
  {"vx_crash_test", (void*)&vx_crash_test},
  {"vx_cpumonitor_start", (void*)&vx_cpumonitor_start},
  {"vx_cpumonitor_stop", (void*)&vx_cpumonitor_stop},
  {"vx_cpumonitor_start_eater", (void*)&vx_cpumonitor_start_eater},
  {"vx_cpumonitor_stop_eater", (void*)&vx_cpumonitor_stop_eater},
  {"vx_get_dump_memory_interval", (void*)&vx_get_dump_memory_interval},
  {"vx_internal_enable_debug_mode_disable_strict_checks", (void*)&vx_internal_enable_debug_mode_disable_strict_checks},
  {"vx_get_user_uri", (void*)&vx_get_user_uri},
  {"vx_get_general_channel_uri", (void*)&vx_get_general_channel_uri},
  {"vx_get_echo_channel_uri", (void*)&vx_get_echo_channel_uri},
  {"vx_get_positional_channel_uri", (void*)&vx_get_positional_channel_uri},
  {"vx_uri_to_string", (void*)&vx_uri_to_string},
  {"vx_get_random_user_id", (void*)&vx_get_random_user_id},
  {"vx_get_random_user_id_ex", (void*)&vx_get_random_user_id_ex},
  {"vx_get_random_channel_uri", (void*)&vx_get_random_channel_uri},
  {"vx_get_random_channel_uri_ex", (void*)&vx_get_random_channel_uri_ex},
  {"vx_req_connector_create_create", (void*)&vx_req_connector_create_create},
  {"vx_req_connector_initiate_shutdown_create", (void*)&vx_req_connector_initiate_shutdown_create},
  {"vx_req_account_login_create", (void*)&vx_req_account_login_create},
  {"vx_req_account_logout_create", (void*)&vx_req_account_logout_create},
  {"vx_req_account_set_login_properties_create", (void*)&vx_req_account_set_login_properties_create},
  {"vx_req_sessiongroup_create_create", (void*)&vx_req_sessiongroup_create_create},
  {"vx_req_sessiongroup_terminate_create", (void*)&vx_req_sessiongroup_terminate_create},
  {"vx_req_sessiongroup_add_session_create", (void*)&vx_req_sessiongroup_add_session_create},
  {"vx_req_sessiongroup_remove_session_create", (void*)&vx_req_sessiongroup_remove_session_create},
  {"vx_req_sessiongroup_set_focus_create", (void*)&vx_req_sessiongroup_set_focus_create},
  {"vx_req_sessiongroup_unset_focus_create", (void*)&vx_req_sessiongroup_unset_focus_create},
  {"vx_req_sessiongroup_reset_focus_create", (void*)&vx_req_sessiongroup_reset_focus_create},
  {"vx_req_sessiongroup_set_tx_session_create", (void*)&vx_req_sessiongroup_set_tx_session_create},
  {"vx_req_sessiongroup_set_tx_all_sessions_create", (void*)&vx_req_sessiongroup_set_tx_all_sessions_create},
  {"vx_req_sessiongroup_set_tx_no_session_create", (void*)&vx_req_sessiongroup_set_tx_no_session_create},
  {"vx_req_session_create_create", (void*)&vx_req_session_create_create},
  {"vx_req_session_media_connect_create", (void*)&vx_req_session_media_connect_create},
  {"vx_req_session_media_disconnect_create", (void*)&vx_req_session_media_disconnect_create},
  {"vx_req_session_terminate_create", (void*)&vx_req_session_terminate_create},
  {"vx_req_session_mute_local_speaker_create", (void*)&vx_req_session_mute_local_speaker_create},
  {"vx_req_session_set_local_speaker_volume_create", (void*)&vx_req_session_set_local_speaker_volume_create},
  {"vx_req_session_set_local_render_volume_create", (void*)&vx_req_session_set_local_render_volume_create},
  {"vx_req_session_channel_invite_user_create", (void*)&vx_req_session_channel_invite_user_create},
  {"vx_req_session_set_participant_volume_for_me_create", (void*)&vx_req_session_set_participant_volume_for_me_create},
  {"vx_req_session_set_participant_mute_for_me_create", (void*)&vx_req_session_set_participant_mute_for_me_create},
  {"vx_req_session_set_3d_position_create", (void*)&vx_req_session_set_3d_position_create},
  {"vx_req_session_set_voice_font_create", (void*)&vx_req_session_set_voice_font_create},
  {"vx_req_account_channel_get_list_create", (void*)&vx_req_account_channel_get_list_create},
  {"vx_req_account_channel_add_acl_create", (void*)&vx_req_account_channel_add_acl_create},
  {"vx_req_account_channel_remove_acl_create", (void*)&vx_req_account_channel_remove_acl_create},
  {"vx_req_account_channel_get_acl_create", (void*)&vx_req_account_channel_get_acl_create},
  {"vx_req_channel_mute_user_create", (void*)&vx_req_channel_mute_user_create},
  {"vx_req_channel_ban_user_create", (void*)&vx_req_channel_ban_user_create},
  {"vx_req_channel_get_banned_users_create", (void*)&vx_req_channel_get_banned_users_create},
  {"vx_req_channel_kick_user_create", (void*)&vx_req_channel_kick_user_create},
  {"vx_req_channel_mute_all_users_create", (void*)&vx_req_channel_mute_all_users_create},
  {"vx_req_connector_mute_local_mic_create", (void*)&vx_req_connector_mute_local_mic_create},
  {"vx_req_connector_mute_local_speaker_create", (void*)&vx_req_connector_mute_local_speaker_create},
  {"vx_req_connector_set_local_mic_volume_create", (void*)&vx_req_connector_set_local_mic_volume_create},
  {"vx_req_connector_set_local_speaker_volume_create", (void*)&vx_req_connector_set_local_speaker_volume_create},
  {"vx_req_connector_get_local_audio_info_create", (void*)&vx_req_connector_get_local_audio_info_create},
  {"vx_req_account_buddy_set_create", (void*)&vx_req_account_buddy_set_create},
  {"vx_req_account_buddy_delete_create", (void*)&vx_req_account_buddy_delete_create},
  {"vx_req_account_list_buddies_and_groups_create", (void*)&vx_req_account_list_buddies_and_groups_create},
  {"vx_req_session_send_message_create", (void*)&vx_req_session_send_message_create},
  {"vx_req_account_set_presence_create", (void*)&vx_req_account_set_presence_create},
  {"vx_req_account_send_subscription_reply_create", (void*)&vx_req_account_send_subscription_reply_create},
  {"vx_req_session_send_notification_create", (void*)&vx_req_session_send_notification_create},
  {"vx_req_account_create_block_rule_create", (void*)&vx_req_account_create_block_rule_create},
  {"vx_req_account_delete_block_rule_create", (void*)&vx_req_account_delete_block_rule_create},
  {"vx_req_account_list_block_rules_create", (void*)&vx_req_account_list_block_rules_create},
  {"vx_req_account_create_auto_accept_rule_create", (void*)&vx_req_account_create_auto_accept_rule_create},
  {"vx_req_account_delete_auto_accept_rule_create", (void*)&vx_req_account_delete_auto_accept_rule_create},
  {"vx_req_account_list_auto_accept_rules_create", (void*)&vx_req_account_list_auto_accept_rules_create},
  {"vx_req_account_update_account_create", (void*)&vx_req_account_update_account_create},
  {"vx_req_account_get_account_create", (void*)&vx_req_account_get_account_create},
  {"vx_req_account_send_sms_create", (void*)&vx_req_account_send_sms_create},
  {"vx_req_aux_connectivity_info_create", (void*)&vx_req_aux_connectivity_info_create},
  {"vx_req_aux_get_render_devices_create", (void*)&vx_req_aux_get_render_devices_create},
  {"vx_req_aux_get_capture_devices_create", (void*)&vx_req_aux_get_capture_devices_create},
  {"vx_req_aux_set_render_device_create", (void*)&vx_req_aux_set_render_device_create},
  {"vx_req_aux_set_capture_device_create", (void*)&vx_req_aux_set_capture_device_create},
  {"vx_req_aux_get_mic_level_create", (void*)&vx_req_aux_get_mic_level_create},
  {"vx_req_aux_get_speaker_level_create", (void*)&vx_req_aux_get_speaker_level_create},
  {"vx_req_aux_set_mic_level_create", (void*)&vx_req_aux_set_mic_level_create},
  {"vx_req_aux_set_speaker_level_create", (void*)&vx_req_aux_set_speaker_level_create},
  {"vx_req_aux_render_audio_start_create", (void*)&vx_req_aux_render_audio_start_create},
  {"vx_req_aux_render_audio_stop_create", (void*)&vx_req_aux_render_audio_stop_create},
  {"vx_req_aux_capture_audio_start_create", (void*)&vx_req_aux_capture_audio_start_create},
  {"vx_req_aux_capture_audio_stop_create", (void*)&vx_req_aux_capture_audio_stop_create},
  {"vx_req_aux_global_monitor_keyboard_mouse_create", (void*)&vx_req_aux_global_monitor_keyboard_mouse_create},
  {"vx_req_aux_set_idle_timeout_create", (void*)&vx_req_aux_set_idle_timeout_create},
  {"vx_req_aux_create_account_create", (void*)&vx_req_aux_create_account_create},
  {"vx_req_aux_reactivate_account_create", (void*)&vx_req_aux_reactivate_account_create},
  {"vx_req_aux_deactivate_account_create", (void*)&vx_req_aux_deactivate_account_create},
  {"vx_req_account_post_crash_dump_create", (void*)&vx_req_account_post_crash_dump_create},
  {"vx_req_aux_reset_password_create", (void*)&vx_req_aux_reset_password_create},
  {"vx_req_sessiongroup_set_session_3d_position_create", (void*)&vx_req_sessiongroup_set_session_3d_position_create},
  {"vx_req_account_get_session_fonts_create", (void*)&vx_req_account_get_session_fonts_create},
  {"vx_req_account_get_template_fonts_create", (void*)&vx_req_account_get_template_fonts_create},
  {"vx_req_aux_start_buffer_capture_create", (void*)&vx_req_aux_start_buffer_capture_create},
  {"vx_req_aux_play_audio_buffer_create", (void*)&vx_req_aux_play_audio_buffer_create},
  {"vx_req_sessiongroup_control_recording_create", (void*)&vx_req_sessiongroup_control_recording_create},
  {"vx_req_sessiongroup_control_playback_create", (void*)&vx_req_sessiongroup_control_playback_create},
  {"vx_req_sessiongroup_set_playback_options_create", (void*)&vx_req_sessiongroup_set_playback_options_create},
  {"vx_req_session_text_connect_create", (void*)&vx_req_session_text_connect_create},
  {"vx_req_session_text_disconnect_create", (void*)&vx_req_session_text_disconnect_create},
  {"vx_req_channel_set_lock_mode_create", (void*)&vx_req_channel_set_lock_mode_create},
  {"vx_req_aux_render_audio_modify_create", (void*)&vx_req_aux_render_audio_modify_create},
  {"vx_req_session_send_dtmf_create", (void*)&vx_req_session_send_dtmf_create},
  {"vx_req_aux_set_vad_properties_create", (void*)&vx_req_aux_set_vad_properties_create},
  {"vx_req_aux_get_vad_properties_create", (void*)&vx_req_aux_get_vad_properties_create},
  {"vx_req_sessiongroup_control_audio_injection_create", (void*)&vx_req_sessiongroup_control_audio_injection_create},
  {"vx_req_account_channel_change_owner_create", (void*)&vx_req_account_channel_change_owner_create},
  {"vx_req_account_send_user_app_data_create", (void*)&vx_req_account_send_user_app_data_create},
  {"vx_req_aux_diagnostic_state_dump_create", (void*)&vx_req_aux_diagnostic_state_dump_create},
  {"vx_req_account_web_call_create", (void*)&vx_req_account_web_call_create},
  {"vx_req_account_anonymous_login_create", (void*)&vx_req_account_anonymous_login_create},
  {"vx_req_account_authtoken_login_create", (void*)&vx_req_account_authtoken_login_create},
  {"vx_req_sessiongroup_get_stats_create", (void*)&vx_req_sessiongroup_get_stats_create},
  {"vx_req_account_send_message_create", (void*)&vx_req_account_send_message_create},
  {"vx_req_aux_notify_application_state_change_create", (void*)&vx_req_aux_notify_application_state_change_create},
  {"vx_req_account_control_communications_create", (void*)&vx_req_account_control_communications_create},
  {"vx_req_session_archive_query_create", (void*)&vx_req_session_archive_query_create},
  {"vx_req_account_archive_query_create", (void*)&vx_req_account_archive_query_create},
  {"vx_req_session_transcription_control_create", (void*)&vx_req_session_transcription_control_create},
  {"vx_req_aux_get_derumbler_properties_create", (void*)&vx_req_aux_get_derumbler_properties_create},
  {"vx_req_aux_set_derumbler_properties_create", (void*)&vx_req_aux_set_derumbler_properties_create},
  {"vx_req_session_chat_history_query_create", (void*)&vx_req_session_chat_history_query_create},
  {"vx_req_account_chat_history_query_create", (void*)&vx_req_account_chat_history_query_create},
  {"vx_req_account_chat_history_get_last_read_create", (void*)&vx_req_account_chat_history_get_last_read_create},
  {"vx_req_session_edit_message_create", (void*)&vx_req_session_edit_message_create},
  {"vx_req_account_edit_message_create", (void*)&vx_req_account_edit_message_create},
  {"vx_req_session_delete_message_create", (void*)&vx_req_session_delete_message_create},
  {"vx_req_account_delete_message_create", (void*)&vx_req_account_delete_message_create},
  {"vx_req_account_get_conversations_create", (void*)&vx_req_account_get_conversations_create},
  {"vx_req_account_chat_history_set_marker_create", (void*)&vx_req_account_chat_history_set_marker_create},
  {"vx_req_account_safe_voice_update_consent_create", (void*)&vx_req_account_safe_voice_update_consent_create},
  {"vx_req_account_safe_voice_get_consent_create", (void*)&vx_req_account_safe_voice_get_consent_create},
  {"vx_req_session_set_presence_custom_metadata_create", (void*)&vx_req_session_set_presence_custom_metadata_create},
  {"vx_req_account_translation_control_create", (void*)&vx_req_account_translation_control_create},
  {"vx_req_account_translate_text_create", (void*)&vx_req_account_translate_text_create},
  {"vx_state_buddy_contact_create", (void*)&vx_state_buddy_contact_create},
  {"vx_state_buddy_contact_free", (void*)&vx_state_buddy_contact_free},
  {"vx_state_buddy_contact_list_create", (void*)&vx_state_buddy_contact_list_create},
  {"vx_state_buddy_contact_list_free", (void*)&vx_state_buddy_contact_list_free},
  {"vx_state_buddy_create", (void*)&vx_state_buddy_create},
  {"vx_state_buddy_free", (void*)&vx_state_buddy_free},
  {"vx_state_buddy_list_create", (void*)&vx_state_buddy_list_create},
  {"vx_state_buddy_list_free", (void*)&vx_state_buddy_list_free},
  {"vx_state_buddy_group_create", (void*)&vx_state_buddy_group_create},
  {"vx_state_buddy_group_free", (void*)&vx_state_buddy_group_free},
  {"vx_state_buddy_group_list_create", (void*)&vx_state_buddy_group_list_create},
  {"vx_state_buddy_group_list_free", (void*)&vx_state_buddy_group_list_free},
  {"vx_participant_create", (void*)&vx_participant_create},
  {"vx_participant_free", (void*)&vx_participant_free},
  {"vx_participant_list_create", (void*)&vx_participant_list_create},
  {"vx_participant_list_free", (void*)&vx_participant_list_free},
  {"vx_state_participant_create", (void*)&vx_state_participant_create},
  {"vx_state_participant_free", (void*)&vx_state_participant_free},
  {"vx_state_participant_list_create", (void*)&vx_state_participant_list_create},
  {"vx_state_participant_list_free", (void*)&vx_state_participant_list_free},
  {"vx_state_session_create", (void*)&vx_state_session_create},
  {"vx_state_session_free", (void*)&vx_state_session_free},
  {"vx_state_session_list_create", (void*)&vx_state_session_list_create},
  {"vx_state_session_list_free", (void*)&vx_state_session_list_free},
  {"vx_state_sessiongroup_create", (void*)&vx_state_sessiongroup_create},
  {"vx_state_sessiongroup_free", (void*)&vx_state_sessiongroup_free},
  {"vx_state_sessiongroup_list_create", (void*)&vx_state_sessiongroup_list_create},
  {"vx_state_sessiongroup_list_free", (void*)&vx_state_sessiongroup_list_free},
  {"vx_state_account_create", (void*)&vx_state_account_create},
  {"vx_state_account_free", (void*)&vx_state_account_free},
  {"vx_state_account_list_create", (void*)&vx_state_account_list_create},
  {"vx_state_account_list_free", (void*)&vx_state_account_list_free},
  {"vx_state_connector_create", (void*)&vx_state_connector_create},
  {"vx_state_connector_free", (void*)&vx_state_connector_free},
  {"vx_state_connector_list_create", (void*)&vx_state_connector_list_create},
  {"vx_state_connector_list_free", (void*)&vx_state_connector_list_free},
  {"vx_channel_create", (void*)&vx_channel_create},
  {"vx_channel_free", (void*)&vx_channel_free},
  {"vx_channel_list_create", (void*)&vx_channel_list_create},
  {"vx_channel_list_free", (void*)&vx_channel_list_free},
  {"vx_voice_font_create", (void*)&vx_voice_font_create},
  {"vx_voice_font_free", (void*)&vx_voice_font_free},
  {"vx_voice_font_list_create", (void*)&vx_voice_font_list_create},
  {"vx_voice_font_list_free", (void*)&vx_voice_font_list_free},
  {"vx_block_rule_create", (void*)&vx_block_rule_create},
  {"vx_block_rule_free", (void*)&vx_block_rule_free},
  {"vx_block_rules_create", (void*)&vx_block_rules_create},
  {"vx_block_rules_free", (void*)&vx_block_rules_free},
  {"vx_auto_accept_rule_create", (void*)&vx_auto_accept_rule_create},
  {"vx_auto_accept_rule_free", (void*)&vx_auto_accept_rule_free},
  {"vx_auto_accept_rules_create", (void*)&vx_auto_accept_rules_create},
  {"vx_auto_accept_rules_free", (void*)&vx_auto_accept_rules_free},
  {"vx_user_channel_create", (void*)&vx_user_channel_create},
  {"vx_user_channel_free", (void*)&vx_user_channel_free},
  {"vx_user_channels_create", (void*)&vx_user_channels_create},
  {"vx_user_channels_free", (void*)&vx_user_channels_free},
  {"vx_connectivity_test_result_create", (void*)&vx_connectivity_test_result_create},
  {"vx_connectivity_test_result_free", (void*)&vx_connectivity_test_result_free},
  {"vx_connectivity_test_results_create", (void*)&vx_connectivity_test_results_create},
  {"vx_connectivity_test_results_free", (void*)&vx_connectivity_test_results_free},
  {"vx_account_create", (void*)&vx_account_create},
  {"vx_account_free", (void*)&vx_account_free},
  {"vx_device_create", (void*)&vx_device_create},
  {"vx_device_free", (void*)&vx_device_free},
  {"vx_devices_create", (void*)&vx_devices_create},
  {"vx_devices_free", (void*)&vx_devices_free},
  {"vx_buddy_create", (void*)&vx_buddy_create},
  {"vx_buddy_free", (void*)&vx_buddy_free},
  {"vx_buddy_list_create", (void*)&vx_buddy_list_create},
  {"vx_buddy_list_free", (void*)&vx_buddy_list_free},
  {"vx_group_create", (void*)&vx_group_create},
  {"vx_group_free", (void*)&vx_group_free},
  {"vx_group_list_create", (void*)&vx_group_list_create},
  {"vx_group_list_free", (void*)&vx_group_list_free},
  {"vx_name_value_pair_create", (void*)&vx_name_value_pair_create},
  {"vx_name_value_pair_free", (void*)&vx_name_value_pair_free},
  {"vx_name_value_pairs_create", (void*)&vx_name_value_pairs_create},
  {"vx_name_value_pairs_free", (void*)&vx_name_value_pairs_free},
  {"vx_conversation_create", (void*)&vx_conversation_create},
  {"vx_conversation_free", (void*)&vx_conversation_free},
  {"vx_conversation_list_create", (void*)&vx_conversation_list_create},
  {"vx_conversation_list_free", (void*)&vx_conversation_list_free},
  {"vx_translated_text_create", (void*)&vx_translated_text_create},
  {"vx_translated_text_free", (void*)&vx_translated_text_free},
  {"vx_translated_text_list_create", (void*)&vx_translated_text_list_create},
  {"vx_translated_text_list_free", (void*)&vx_translated_text_list_free},
  {"vx_string_list_create", (void*)&vx_string_list_create},
  {"vx_string_list_free", (void*)&vx_string_list_free},
};
static const trt_named_fn k_playfab_core_fns[] = {
  {"PFInitialize", (void*)&PFInitialize},
  {"PFServicesInitialize", (void*)&PFServicesInitialize},
  {"PFUninitializeAsync", (void*)&PFUninitializeAsync},
  {"PFServicesUninitializeAsync", (void*)&PFServicesUninitializeAsync},
  {"PFMemSetFunctions", (void*)&PFMemSetFunctions},
  {"PFServiceConfigCreateHandle", (void*)&PFServiceConfigCreateHandle},
  {"PFServiceConfigDuplicateHandle", (void*)&PFServiceConfigDuplicateHandle},
  {"PFServiceConfigCloseHandle", (void*)&PFServiceConfigCloseHandle},
  {"PFEntityDuplicateHandle", (void*)&PFEntityDuplicateHandle},
  {"PFEntityCloseHandle", (void*)&PFEntityCloseHandle},
  {"PFEntityGetEntityKey", (void*)&PFEntityGetEntityKey},
  {"PFEntityGetEntityTokenAsync", (void*)&PFEntityGetEntityTokenAsync},
  {"PFEntityGetEntityTokenGetResultSize", (void*)&PFEntityGetEntityTokenGetResultSize},
  {"PFEntityGetEntityTokenGetResult", (void*)&PFEntityGetEntityTokenGetResult},
  {"PFAuthenticationLoginWithCustomIDAsync", (void*)&PFAuthenticationLoginWithCustomIDAsync},
  {"PFAuthenticationLoginWithCustomIDGetResultSize", (void*)&PFAuthenticationLoginWithCustomIDGetResultSize},
  {"PFAuthenticationLoginWithCustomIDGetResult", (void*)&PFAuthenticationLoginWithCustomIDGetResult},
  {"PFAuthenticationLoginWithXUserAsync", (void*)&PFAuthenticationLoginWithXUserAsync},
  {"PFAuthenticationLoginWithXUserGetResultSize", (void*)&PFAuthenticationLoginWithXUserGetResultSize},
  {"PFAuthenticationLoginWithXUserGetResult", (void*)&PFAuthenticationLoginWithXUserGetResult},
  {"PFAuthenticationLoginWithSteamAsync", (void*)&PFAuthenticationLoginWithSteamAsync},
  {"PFAuthenticationLoginWithSteamGetResultSize", (void*)&PFAuthenticationLoginWithSteamGetResultSize},
  {"PFAuthenticationLoginWithSteamGetResult", (void*)&PFAuthenticationLoginWithSteamGetResult},
  {"PFAuthenticationLoginWithAppleAsync", (void*)&PFAuthenticationLoginWithAppleAsync},
  {"PFAuthenticationLoginWithAppleGetResultSize", (void*)&PFAuthenticationLoginWithAppleGetResultSize},
  {"PFAuthenticationLoginWithAppleGetResult", (void*)&PFAuthenticationLoginWithAppleGetResult},
  {"PFAuthenticationLoginWithGoogleAsync", (void*)&PFAuthenticationLoginWithGoogleAsync},
  {"PFAuthenticationLoginWithGoogleGetResultSize", (void*)&PFAuthenticationLoginWithGoogleGetResultSize},
  {"PFAuthenticationLoginWithGoogleGetResult", (void*)&PFAuthenticationLoginWithGoogleGetResult},
  {"PFAuthenticationLoginWithFacebookAsync", (void*)&PFAuthenticationLoginWithFacebookAsync},
  {"PFAuthenticationLoginWithFacebookGetResultSize", (void*)&PFAuthenticationLoginWithFacebookGetResultSize},
  {"PFAuthenticationLoginWithFacebookGetResult", (void*)&PFAuthenticationLoginWithFacebookGetResult},
  {"PFAuthenticationLoginWithNintendoAsync", (void*)&PFAuthenticationLoginWithNintendoAsync},
  {"PFAuthenticationLoginWithNintendoGetResultSize", (void*)&PFAuthenticationLoginWithNintendoGetResultSize},
  {"PFAuthenticationLoginWithNintendoGetResult", (void*)&PFAuthenticationLoginWithNintendoGetResult},
  {"PFAuthenticationLoginWithPlayStationAsync", (void*)&PFAuthenticationLoginWithPlayStationAsync},
  {"PFAuthenticationLoginWithPlayStationGetResultSize", (void*)&PFAuthenticationLoginWithPlayStationGetResultSize},
  {"PFAuthenticationLoginWithPlayStationGetResult", (void*)&PFAuthenticationLoginWithPlayStationGetResult},
  {"PFAuthenticationLoginWithOpenIdConnectAsync", (void*)&PFAuthenticationLoginWithOpenIdConnectAsync},
  {"PFAuthenticationLoginWithOpenIdConnectGetResultSize", (void*)&PFAuthenticationLoginWithOpenIdConnectGetResultSize},
  {"PFAuthenticationLoginWithOpenIdConnectGetResult", (void*)&PFAuthenticationLoginWithOpenIdConnectGetResult},
  {"PFAuthenticationLoginWithEmailAddressAsync", (void*)&PFAuthenticationLoginWithEmailAddressAsync},
  {"PFAuthenticationLoginWithEmailAddressGetResultSize", (void*)&PFAuthenticationLoginWithEmailAddressGetResultSize},
  {"PFAuthenticationLoginWithEmailAddressGetResult", (void*)&PFAuthenticationLoginWithEmailAddressGetResult},
  {"PFAuthenticationLoginWithAndroidDeviceIDAsync", (void*)&PFAuthenticationLoginWithAndroidDeviceIDAsync},
  {"PFAuthenticationLoginWithAndroidDeviceIDGetResultSize", (void*)&PFAuthenticationLoginWithAndroidDeviceIDGetResultSize},
  {"PFAuthenticationLoginWithAndroidDeviceIDGetResult", (void*)&PFAuthenticationLoginWithAndroidDeviceIDGetResult},
  {"PFAuthenticationLoginWithIOSDeviceIDAsync", (void*)&PFAuthenticationLoginWithIOSDeviceIDAsync},
  {"PFAuthenticationLoginWithIOSDeviceIDGetResultSize", (void*)&PFAuthenticationLoginWithIOSDeviceIDGetResultSize},
  {"PFAuthenticationLoginWithIOSDeviceIDGetResult", (void*)&PFAuthenticationLoginWithIOSDeviceIDGetResult},
  {"PFAuthenticationServerLoginWithCustomIDAsync", (void*)&PFAuthenticationServerLoginWithCustomIDAsync},
  {"PFAuthenticationServerLoginWithCustomIDGetResultSize", (void*)&PFAuthenticationServerLoginWithCustomIDGetResultSize},
  {"PFAuthenticationServerLoginWithCustomIDGetResult", (void*)&PFAuthenticationServerLoginWithCustomIDGetResult},
  {"PFAuthenticationServerLoginWithServerCustomIdAsync", (void*)&PFAuthenticationServerLoginWithServerCustomIdAsync},
  {"PFAuthenticationServerLoginWithServerCustomIdGetResultSize", (void*)&PFAuthenticationServerLoginWithServerCustomIdGetResultSize},
  {"PFAuthenticationServerLoginWithServerCustomIdGetResult", (void*)&PFAuthenticationServerLoginWithServerCustomIdGetResult},
};
static const trt_named_fn k_playfab_mp_fns[] = {
  {"PFMultiplayerInitialize", (void*)&PFMultiplayerInitialize},
  {"PFMultiplayerUninitialize", (void*)&PFMultiplayerUninitialize},
  {"PFMultiplayerSetEntityToken", (void*)&PFMultiplayerSetEntityToken},
  {"PFMultiplayerCreateAndJoinLobby", (void*)&PFMultiplayerCreateAndJoinLobby},
  {"PFMultiplayerJoinLobby", (void*)&PFMultiplayerJoinLobby},
  {"PFMultiplayerCreateAndJoinLobbyWithEntityHandle", (void*)&PFMultiplayerCreateAndJoinLobbyWithEntityHandle},
  {"PFMultiplayerJoinLobbyWithEntityHandle", (void*)&PFMultiplayerJoinLobbyWithEntityHandle},
  {"PFMultiplayerFindLobbies", (void*)&PFMultiplayerFindLobbies},
  {"PFMultiplayerStartProcessingLobbyStateChanges", (void*)&PFMultiplayerStartProcessingLobbyStateChanges},
  {"PFMultiplayerFinishProcessingLobbyStateChanges", (void*)&PFMultiplayerFinishProcessingLobbyStateChanges},
  {"PFMultiplayerStartProcessingMatchmakingStateChanges", (void*)&PFMultiplayerStartProcessingMatchmakingStateChanges},
  {"PFMultiplayerFinishProcessingMatchmakingStateChanges", (void*)&PFMultiplayerFinishProcessingMatchmakingStateChanges},
  {"PFMultiplayerCreateMatchmakingTicket", (void*)&PFMultiplayerCreateMatchmakingTicket},
  {"PFMultiplayerCancelMatchmakingTicket", (void*)&PFMultiplayerCancelMatchmakingTicket},
  {"PFMultiplayerGetErrorMessage", (void*)&PFMultiplayerGetErrorMessage},
  {"PFLobbyLeave", (void*)&PFLobbyLeave},
  {"PFLobbyGetConnectionString", (void*)&PFLobbyGetConnectionString},
  {"PFLobbyGetLobbyId", (void*)&PFLobbyGetLobbyId},
  {"PFLobbyGetMembers", (void*)&PFLobbyGetMembers},
  {"PFLobbySetCustomContext", (void*)&PFLobbySetCustomContext},
  {"PFLobbyGetCustomContext", (void*)&PFLobbyGetCustomContext},
};
static const trt_named_fn k_party_fns[] = {
  {"?GetSingleton@PartyManager@Party@@SAAEAV12@XZ", (void*)&party_GetSingleton},
  {"?Initialize@PartyManager@Party@@QEAAIPEBD@Z", (void*)&party_Initialize_title},
  {"?Initialize@PartyManager@Party@@QEAAIPEBUPartyInitializationConfiguration@2@@Z", (void*)&party_Initialize_config},
  {"?Cleanup@PartyManager@Party@@QEAAXXZ", (void*)&party_Cleanup},
  {"?GetErrorMessage@PartyManager@Party@@SAIIPEAPEBD@Z", (void*)&party_GetErrorMessage},
  {"?CreateLocalUser@PartyManager@Party@@QEAAIPEBD0PEAPEAVPartyLocalUser@2@@Z", (void*)&party_CreateLocalUser_v1},
  {"?CreateLocalUser@PartyManager@Party@@QEAAIPEAUPFEntity@@PEAPEAVPartyLocalUser@2@@Z", (void*)&party_CreateLocalUser_v2},
  {"?CreateLocalUser@PartyManager@Party@@QEAAIPEAXPEAPEAVPartyLocalUser@2@@Z", (void*)&party_CreateLocalUser_v2},
  {"?DestroyLocalUser@PartyManager@Party@@QEAAIPEAVPartyLocalUser@2@PEAX@Z", (void*)&party_DestroyLocalUser},
  {"?GetLocalUsers@PartyManager@Party@@QEAAIPEAIPEAPEAVPartyLocalUser@2@@Z", (void*)&party_GetLocalUsers},
  {"?GetLocalDevice@PartyManager@Party@@QEAAIPEAPEAVPartyDevice@2@@Z", (void*)&party_GetLocalDevice},
  {"?CreateNewNetwork@PartyManager@Party@@QEAAIPEBVPartyLocalUser@2@PEBUPartyNetworkConfiguration@2@IPEBUPartyRegion@2@PEBUPartyInvitationConfiguration@2@PEAXPEAUPartyNetworkDescriptor@2@PEAD@Z", (void*)&party_CreateNewNetwork},
  {"?ConnectToNetwork@PartyManager@Party@@QEAAIPEBUPartyNetworkDescriptor@2@PEAXPEAPEAVPartyNetwork@2@@Z", (void*)&party_ConnectToNetwork},
  {"?StartProcessingStateChanges@PartyManager@Party@@QEAAIPEAIPEAPEBUPartyStateChange@2@@Z", (void*)&party_StartProcessingStateChanges},
  {"?FinishProcessingStateChanges@PartyManager@Party@@QEAAIIPEAPEBUPartyStateChange@2@@Z", (void*)&party_FinishProcessingStateChanges},
  {"?SerializeNetworkDescriptor@PartyManager@Party@@SAIPEBUPartyNetworkDescriptor@2@PEADPEAI@Z", (void*)&party_SerializeNetworkDescriptor},
  {"?DeserializeNetworkDescriptor@PartyManager@Party@@SAIPEBDPEAUPartyNetworkDescriptor@2@@Z", (void*)&party_DeserializeNetworkDescriptor},
};
static const trt_named_fn k_xgameruntime_fns[] = {
  {"XAsyncGetStatus", (void*)&XAsyncGetStatus},
  {"XAsyncCancel", (void*)&XAsyncCancel},
};
}  // namespace

extern "C" int trt_bridge_register_vivox_playfab(void) {
  static const char* const k_vivox_dlls[] = {"vx_sdk.dll", "vivoxsdk.dll"};
  for (const char* dll : k_vivox_dlls) {
    trt_module_register(dll, TRT_ROUTE_BUILTIN, k_vivox_fns,
                        static_cast<int>(sizeof(k_vivox_fns) /
                                         sizeof(k_vivox_fns[0])));
  }
  static const char* const k_pf_core_dlls[] = {"PlayFabCore.dll",
                                               "PlayFabServices.dll"};
  for (const char* dll : k_pf_core_dlls) {
    trt_module_register(dll, TRT_ROUTE_BUILTIN, k_playfab_core_fns,
                        static_cast<int>(sizeof(k_playfab_core_fns) /
                                         sizeof(k_playfab_core_fns[0])));
  }
  trt_module_register("PlayFabMultiplayer.dll", TRT_ROUTE_BUILTIN,
                      k_playfab_mp_fns,
                      static_cast<int>(sizeof(k_playfab_mp_fns) /
                                       sizeof(k_playfab_mp_fns[0])));
  trt_module_register("Party.dll", TRT_ROUTE_BUILTIN, k_party_fns,
                      static_cast<int>(sizeof(k_party_fns) /
                                       sizeof(k_party_fns[0])));
  trt_module_register("xgameruntime.dll", TRT_ROUTE_BUILTIN,
                      k_xgameruntime_fns,
                      static_cast<int>(sizeof(k_xgameruntime_fns) /
                                       sizeof(k_xgameruntime_fns[0])));
  return 0;
}

