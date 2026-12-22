// tiramisu/src/trt/bridge_net_services.cpp
// R11 slice 1: sensapi / rasapi32 / httpapi / websocket honest surface,
// extracted read-only from the paused honestsurf draft
// (~/tiramisu-fix-honestsurf, bridge_honest_surfaces.cpp) with the
// corrections the R11 brief mandates, plus three more the draft/brief
// got wrong and verification against Wine headers / Microsoft docs
// caught:
//   * ERROR_CANNOT_FIND_PHONEBOOK_ENTRY is 623 (raserror.h RASBASE+23),
//     not the brief's 624 (that is ERROR_CANNOT_WRITE_PHONEBOOK).
//   * RasGetErrorString on a too-small buffer returns
//     ERROR_INSUFFICIENT_BUFFER (122), not RAS ERROR_BUFFER_TOO_SMALL
//     (603); unknown codes return ERROR_INVALID_PARAMETER, not a
//     generic formatted string.
//   * websocket.dll has no WebSocketGet/SetHandleProperty export. Its
//     real surface is 13 functions; the one the draft missed is
//     WebSocketGetGlobalProperty. Registering invented names would be
//     a fake surface, so the real 13 are registered instead.
// Export total is therefore 59 (sensapi 3 + rasapi32 22 + httpapi 21 +
// websocket 13); the brief's "58" miscounted its own rasapi32 list
// (11 A/W pairs = 22, not 20).
//
// Honesty rule: never fake connected/online/listening. No constant-TRUE
// network answers, no invented adapter/connection/server/session, no
// success return for a dial, handshake or request queue that does not
// exist. Documented failure + named log beats fake success.
//
//   sensapi   IsNetworkAlive answers from a cached WAN reachability
//             probe, labelled NETWORK_ALIVE_WAN (never LAN without
//             local-interface evidence, never AOL); probe failure is a
//             named unknown, not a bare offline claim.
//             IsDestinationReachableA/W named-fail (the API carries no
//             port and ICMP is unavailable; a guessed-port probe or
//             DNS-as-reachable would be a fake answer).
//   rasapi32  enumeration truthful-empty (no connections, phonebook
//             entries or devices exist), RasDial named-fail with a
//             NULL connection, handle calls ERROR_INVALID_HANDLE,
//             RasGetErrorString really formats the codes this bridge
//             returns.
//   httpapi   HttpInitialize validates version/flags/reserved, then
//             everything named-fails: no HTTP server, no fake request
//             queue/session/listening state (self-hosting unavailable;
//             UPnP/NAT reachability is a separate item and is not
//             implied).
//   websocket every entry point E_NOTIMPL named, outs nulled. Distinct
//             from WinHTTP WebSocket, which is real (bridge_winhttp).
//
// Every first failure logs one plain-words line naming the family and
// the entry point, so telemetry/log readers see the cause, not a bare
// code.
#include "bridge_net_services.h"

#include "net_http.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" void TRT_STDCALL trt_SetLastError(u32 e);

namespace {

// ---- HRESULT / Win32 error constants (documented values) ----
constexpr i32 k_e_notimpl = static_cast<i32>(0x80004001u);

constexpr u32 k_error_success = 0;
constexpr u32 k_error_invalid_handle = 6;
constexpr u32 k_error_not_supported = 50;
constexpr u32 k_error_invalid_parameter = 87;
constexpr u32 k_error_insufficient_buffer = 122;
constexpr u32 k_error_buffer_too_small = 603;  // RASBASE+3
constexpr u32 k_error_cannot_find_phonebook_entry = 623;  // RASBASE+23
constexpr u32 k_error_cannot_write_phonebook = 624;       // RASBASE+24
constexpr u32 k_error_invalid_size = 632;                 // RASBASE+32

// Log each (family, entry point) once: enum/probe calls can repeat every
// frame in a title that polls, and the first line already names the cause.
std::mutex g_logged_mu;
std::vector<std::string> g_logged;

void log_once(const char* family, const char* what, const char* verdict) {
  const std::string key = std::string(family) + "!" + what;
  {
    std::lock_guard<std::mutex> lk(g_logged_mu);
    for (const std::string& seen : g_logged)
      if (seen == key) return;
    g_logged.push_back(key);
  }
  char line[320];
  snprintf(line, sizeof(line), "trt: %s %s -> %s", family, what, verdict);
  trt_core_log(line);
}

i32 hr_fail(const char* family, const char* what, i32 hr,
            const char* verdict) {
  log_once(family, what, verdict);
  return hr;
}

u32 err_fail(const char* family, const char* what, u32 error,
             const char* verdict) {
  log_once(family, what, verdict);
  return error;
}

}  // namespace

extern "C" {

// ---- sensapi.dll: System Event Notification Service connectivity ----
// NETWORK_ALIVE_LAN 0x1 / NETWORK_ALIVE_WAN 0x2 / NETWORK_ALIVE_AOL 0x4
// (Wine sensapi.h). There is no local-interface source yet (iphlpapi
// adapter enumeration is honest-empty), so the LAN bit can never be
// set truthfully here. The only evidence available is the same TCP
// reachability probe wininet uses, and that is WAN evidence: success
// sets NETWORK_ALIVE_WAN, never LAN, never AOL. The probe result is
// cached (30 s TTL) so a polling title does not pay a 1 s blocking
// connect per call. Probe failure is a named unknown -- FALSE,
// flags=0, ERROR_NOT_SUPPORTED -- not a claim that the console is
// offline (a LAN-only title on a networked-but-internetless console
// must not be told a proven "no connection" we did not prove).
namespace {

constexpr u32 k_network_alive_wan = 0x00000002u;
constexpr u64 k_probe_ttl_ms = 30000;

std::mutex g_probe_mu;
trt_net_services_probe_fn g_probe_override = nullptr;
trt_net_services_clock_fn g_clock_override = nullptr;
bool g_probe_cached = false;
bool g_probe_up = false;
u64 g_probe_at_ms = 0;

u64 probe_now_ms() {
  if (g_clock_override) return g_clock_override();
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

bool wan_probe_up() {
  std::lock_guard<std::mutex> lk(g_probe_mu);
  const u64 now = probe_now_ms();
  if (g_probe_cached && now >= g_probe_at_ms &&
      now - g_probe_at_ms < k_probe_ttl_ms)
    return g_probe_up;
  const int up = g_probe_override
                     ? g_probe_override()
                     : trt_net_probe("8.8.8.8", 53, 1000);
  g_probe_cached = true;
  g_probe_up = up != 0;
  g_probe_at_ms = now;
  return g_probe_up;
}

}  // namespace

void trt_net_services_set_probe_for_test(trt_net_services_probe_fn fn) {
  std::lock_guard<std::mutex> lk(g_probe_mu);
  g_probe_override = fn;
  g_probe_cached = false;
}

void trt_net_services_set_clock_for_test(trt_net_services_clock_fn fn) {
  std::lock_guard<std::mutex> lk(g_probe_mu);
  g_clock_override = fn;
  g_probe_cached = false;
}

int TRT_GUEST_ABI trt_ns_IsNetworkAlive(u32* flags) {
  if (!flags) {
    trt_SetLastError(k_error_invalid_parameter);
    return 0;
  }
  if (wan_probe_up()) {
    *flags = k_network_alive_wan;
    trt_SetLastError(k_error_success);
    return 1;
  }
  *flags = 0;
  log_once("sensapi", "IsNetworkAlive",
           "FALSE, flags=0, ERROR_NOT_SUPPORTED (sensapi: IsNetworkAlive "
           "unknown (probe failed; stack state not proven))");
  trt_SetLastError(k_error_not_supported);
  return 0;
}

namespace {

// QOCINFO { DWORD dwSize; DWORD dwFlags; DWORD dwInSpeed; DWORD
// dwOutSpeed; }. Speeds are zeroed (unknown), never invented bandwidth;
// dwFlags zeroed too -- no reachability is being claimed.
int destination_reachable(const char* what, bool dest_present, void* qoc) {
  if (qoc) {
    u32* fields = static_cast<u32*>(qoc);
    if (fields[0] >= 8) fields[1] = 0;
    if (fields[0] >= 12) fields[2] = 0;
    if (fields[0] >= 16) fields[3] = 0;
  }
  if (!dest_present) {
    trt_SetLastError(k_error_invalid_parameter);
    return 0;
  }
  log_once("sensapi", what,
           "FALSE, ERROR_NOT_SUPPORTED (destination reachability is not "
           "implemented here; no guessed-port probe, DNS is not "
           "reachability)");
  trt_SetLastError(k_error_not_supported);
  return 0;
}

}  // namespace

int TRT_GUEST_ABI trt_ns_IsDestinationReachableA(const char* dest,
                                                 void* qoc) {
  return destination_reachable("IsDestinationReachableA",
                               dest != nullptr && *dest != '\0', qoc);
}
int TRT_GUEST_ABI trt_ns_IsDestinationReachableW(const u16* dest, void* qoc) {
  return destination_reachable("IsDestinationReachableW",
                               dest != nullptr && *dest != 0, qoc);
}

// ---- rasapi32.dll: Remote Access Service (dial-up/VPN) ----
// There is no RAS stack, phonebook, or modem here, and none is
// invented. Enumeration is truthful-empty (zero connections/entries/
// devices); anything that would dial or act on a connection fails
// named. Return values are RAS/Win32 error codes, as documented.
namespace {

u32 ras_enum_empty(const char* what, void* entries, u32* cb, u32* count) {
  if (!cb || !count) return k_error_invalid_parameter;
  if (entries) {
    // The caller must identify its structure version via the first
    // entry's dwSize. A buffer too small to even hold dwSize, a zero
    // dwSize, or a dwSize larger than the buffer the caller says it
    // supplied is ERROR_INVALID_SIZE (632), as documented. Any
    // plausible version size is accepted: with zero entries to write,
    // the exact RASCONN/RASENTRYNAME/RASDEVINFO version does not
    // change the truthful answer, and rejecting a real older struct
    // would break the continuable empty path.
    if (*cb < 4) {
      *count = 0;
      return err_fail("rasapi32", what, k_error_invalid_size,
                      "ERROR_INVALID_SIZE (buffer cannot hold the first "
                      "entry's dwSize)");
    }
    const u32 dw_size = *static_cast<const u32*>(entries);
    if (dw_size == 0 || dw_size > *cb) {
      *count = 0;
      return err_fail("rasapi32", what, k_error_invalid_size,
                      "ERROR_INVALID_SIZE (first entry dwSize does not "
                      "fit the supplied buffer)");
    }
  }
  *count = 0;
  *cb = 0;  // zero entries need zero bytes
  log_once("rasapi32", what,
           "success with zero entries (no RAS connections, phonebook "
           "entries, or devices exist here)");
  return k_error_success;
}

u32 ras_dial(const char* what, void** conn_out) {
  if (conn_out) *conn_out = nullptr;
  return err_fail("rasapi32", what, k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no dial-up/VPN stack exists "
                  "here; no connection was dialed)");
}

u32 ras_invalid_handle(const char* what) {
  return err_fail("rasapi32", what, k_error_invalid_handle,
                  "ERROR_INVALID_HANDLE (no RAS connection can exist "
                  "here)");
}

}  // namespace

u32 TRT_GUEST_ABI trt_ns_RasDialA(const void* extensions,
                                  const char* phonebook, void* params,
                                  u32 notifier_type, void* notifier,
                                  void** conn_out) {
  (void)extensions;
  (void)phonebook;
  (void)params;
  (void)notifier_type;
  (void)notifier;
  return ras_dial("RasDialA", conn_out);
}
u32 TRT_GUEST_ABI trt_ns_RasDialW(const void* extensions,
                                  const u16* phonebook, void* params,
                                  u32 notifier_type, void* notifier,
                                  void** conn_out) {
  (void)extensions;
  (void)phonebook;
  (void)params;
  (void)notifier_type;
  (void)notifier;
  return ras_dial("RasDialW", conn_out);
}
u32 TRT_GUEST_ABI trt_ns_RasEnumConnectionsA(void* conns, u32* cb,
                                             u32* count) {
  return ras_enum_empty("RasEnumConnectionsA", conns, cb, count);
}
u32 TRT_GUEST_ABI trt_ns_RasEnumConnectionsW(void* conns, u32* cb,
                                             u32* count) {
  return ras_enum_empty("RasEnumConnectionsW", conns, cb, count);
}
u32 TRT_GUEST_ABI trt_ns_RasEnumEntriesA(void* reserved,
                                         const char* phonebook, void* entries,
                                         u32* cb, u32* count) {
  (void)reserved;
  (void)phonebook;
  return ras_enum_empty("RasEnumEntriesA", entries, cb, count);
}
u32 TRT_GUEST_ABI trt_ns_RasEnumEntriesW(void* reserved,
                                         const u16* phonebook, void* entries,
                                         u32* cb, u32* count) {
  (void)reserved;
  (void)phonebook;
  return ras_enum_empty("RasEnumEntriesW", entries, cb, count);
}
u32 TRT_GUEST_ABI trt_ns_RasEnumDevicesA(void* devices, u32* cb,
                                         u32* count) {
  return ras_enum_empty("RasEnumDevicesA", devices, cb, count);
}
u32 TRT_GUEST_ABI trt_ns_RasEnumDevicesW(void* devices, u32* cb,
                                         u32* count) {
  return ras_enum_empty("RasEnumDevicesW", devices, cb, count);
}
u32 TRT_GUEST_ABI trt_ns_RasGetConnectStatusA(void* conn, void* status) {
  (void)conn;
  (void)status;
  return ras_invalid_handle("RasGetConnectStatusA");
}
u32 TRT_GUEST_ABI trt_ns_RasGetConnectStatusW(void* conn, void* status) {
  (void)conn;
  (void)status;
  return ras_invalid_handle("RasGetConnectStatusW");
}
u32 TRT_GUEST_ABI trt_ns_RasHangUpA(void* conn) {
  (void)conn;
  return ras_invalid_handle("RasHangUpA");
}
u32 TRT_GUEST_ABI trt_ns_RasHangUpW(void* conn) {
  (void)conn;
  return ras_invalid_handle("RasHangUpW");
}
u32 TRT_GUEST_ABI trt_ns_RasGetProjectionInfoA(void* conn, u32 projection,
                                               void* buf, u32* cb) {
  (void)conn;
  (void)projection;
  (void)buf;
  if (cb) *cb = 0;
  return ras_invalid_handle("RasGetProjectionInfoA");
}
u32 TRT_GUEST_ABI trt_ns_RasGetProjectionInfoW(void* conn, u32 projection,
                                               void* buf, u32* cb) {
  (void)conn;
  (void)projection;
  (void)buf;
  if (cb) *cb = 0;
  return ras_invalid_handle("RasGetProjectionInfoW");
}
u32 TRT_GUEST_ABI trt_ns_RasGetEntryPropertiesA(const char* phonebook,
                                                const char* entry, void* props,
                                                u32* cb_props,
                                                void* device_info,
                                                u32* cb_device_info) {
  (void)phonebook;
  (void)entry;
  (void)props;
  (void)device_info;
  if (cb_props) *cb_props = 0;
  if (cb_device_info) *cb_device_info = 0;
  return err_fail("rasapi32", "RasGetEntryPropertiesA",
                  k_error_cannot_find_phonebook_entry,
                  "ERROR_CANNOT_FIND_PHONEBOOK_ENTRY (623; no RAS "
                  "phonebook exists here)");
}
u32 TRT_GUEST_ABI trt_ns_RasGetEntryPropertiesW(const u16* phonebook,
                                                const u16* entry, void* props,
                                                u32* cb_props,
                                                void* device_info,
                                                u32* cb_device_info) {
  (void)phonebook;
  (void)entry;
  (void)props;
  (void)device_info;
  if (cb_props) *cb_props = 0;
  if (cb_device_info) *cb_device_info = 0;
  return err_fail("rasapi32", "RasGetEntryPropertiesW",
                  k_error_cannot_find_phonebook_entry,
                  "ERROR_CANNOT_FIND_PHONEBOOK_ENTRY (623; no RAS "
                  "phonebook exists here)");
}
u32 TRT_GUEST_ABI trt_ns_RasValidateEntryNameA(const char* phonebook,
                                               const char* entry) {
  (void)phonebook;
  (void)entry;
  return err_fail("rasapi32", "RasValidateEntryNameA",
                  k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no RAS phonebook exists here)");
}
u32 TRT_GUEST_ABI trt_ns_RasValidateEntryNameW(const u16* phonebook,
                                               const u16* entry) {
  (void)phonebook;
  (void)entry;
  return err_fail("rasapi32", "RasValidateEntryNameW",
                  k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no RAS phonebook exists here)");
}
u32 TRT_GUEST_ABI trt_ns_RasGetCountryInfoA(void* info, u32* cb) {
  (void)info;
  if (cb) *cb = 0;
  return err_fail("rasapi32", "RasGetCountryInfoA", k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no RAS stack exists here)");
}
u32 TRT_GUEST_ABI trt_ns_RasGetCountryInfoW(void* info, u32* cb) {
  (void)info;
  if (cb) *cb = 0;
  return err_fail("rasapi32", "RasGetCountryInfoW", k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no RAS stack exists here)");
}

// RasGetErrorStringA/W really formats the codes this bridge returns
// (documented message text, not a generic placeholder). Unknown code
// or NULL buffer is ERROR_INVALID_PARAMETER; a buffer that cannot
// hold the whole string is ERROR_INSUFFICIENT_BUFFER (122), both as
// documented for this API. Buffer size is in characters.
namespace {

const char* ras_error_text(u32 error) {
  switch (error) {
    case k_error_invalid_handle: return "The handle is invalid.";
    case k_error_not_supported: return "The request is not supported.";
    case k_error_invalid_parameter: return "The parameter is incorrect.";
    case k_error_insufficient_buffer:
      return "The data area passed to a system call is too small.";
    case k_error_buffer_too_small:
      return "The caller's buffer is too small.";
    case k_error_cannot_find_phonebook_entry:
      return "Cannot find the specified phone book entry.";
    case k_error_cannot_write_phonebook:
      return "Cannot write the phone book file.";
    case k_error_invalid_size: return "Incorrect structure size.";
    default: return nullptr;
  }
}

}  // namespace

u32 TRT_GUEST_ABI trt_ns_RasGetErrorStringA(u32 error, char* buf, u32 size) {
  const char* text = ras_error_text(error);
  if (!buf || size == 0 || !text) return k_error_invalid_parameter;
  const u32 need = static_cast<u32>(strlen(text)) + 1;
  if (size < need) return k_error_insufficient_buffer;
  memcpy(buf, text, need);
  return k_error_success;
}
u32 TRT_GUEST_ABI trt_ns_RasGetErrorStringW(u32 error, u16* buf, u32 size) {
  const char* text = ras_error_text(error);
  if (!buf || size == 0 || !text) return k_error_invalid_parameter;
  const u32 need = static_cast<u32>(strlen(text)) + 1;
  if (size < need) return k_error_insufficient_buffer;
  for (u32 i = 0; i < need; ++i) buf[i] = static_cast<u16>(text[i]);
  return k_error_success;
}

}  // extern "C"

namespace {

// ---- httpapi.dll: HTTP Server API ----
// No HTTP server exists here and none is simulated: a title that wants
// to self-host gets ERROR_NOT_SUPPORTED at HttpInitialize (the
// documented first call) instead of a fake request queue that never
// receives anything, and never a listening state it cannot reach.
// ID/handle-based close/cancel calls answer ERROR_INVALID_HANDLE /
// ERROR_INVALID_PARAMETER because no such object can exist.
// HTTPAPI_VERSION is a 4-byte struct passed by value (one x86 slot);
// the *_ID types are u64 (two x86 slots, wide mask in x86_bridge.cpp).
u32 http_not_supported(const char* what) {
  return err_fail("httpapi", what, k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (httpapi: HTTP server unsupported "
                  "(self-hosting unavailable))");
}
u32 http_invalid_handle(const char* what) {
  return err_fail("httpapi", what, k_error_invalid_handle,
                  "ERROR_INVALID_HANDLE (no HTTP request queue can "
                  "exist here)");
}
u32 http_invalid_parameter(const char* what) {
  return err_fail("httpapi", what, k_error_invalid_parameter,
                  "ERROR_INVALID_PARAMETER (no HTTP server session or "
                  "URL group can exist here)");
}

// HTTP_INITIALIZE_SERVER 0x1 / HTTP_INITIALIZE_CONFIG 0x2 (Wine http.h).
bool http_flags_valid(u32 flags) {
  return flags != 0 && (flags & ~0x00000003u) == 0;
}

}  // namespace

extern "C" {

u32 TRT_GUEST_ABI trt_ns_HttpInitialize(u32 version, u32 flags,
                                        void* reserved) {
  // HTTPAPI_VERSION { USHORT major; USHORT minor; } by value: major in
  // the low half. Only 1.0 and 2.0 exist.
  const u32 major = version & 0xFFFFu;
  const u32 minor = version >> 16;
  if (!((major == 1 || major == 2) && minor == 0) ||
      !http_flags_valid(flags) || reserved != nullptr) {
    return err_fail("httpapi", "HttpInitialize",
                    k_error_invalid_parameter,
                    "ERROR_INVALID_PARAMETER (version must be 1.0 or "
                    "2.0, flags SERVER/CONFIG, reserved NULL)");
  }
  return http_not_supported("HttpInitialize");
}
u32 TRT_GUEST_ABI trt_ns_HttpTerminate(u32 flags, void* reserved) {
  if (!http_flags_valid(flags) || reserved != nullptr) {
    return err_fail("httpapi", "HttpTerminate",
                    k_error_invalid_parameter,
                    "ERROR_INVALID_PARAMETER (flags SERVER/CONFIG, "
                    "reserved NULL)");
  }
  return http_not_supported("HttpTerminate");
}
u32 TRT_GUEST_ABI trt_ns_HttpCreateHttpHandle(void** handle_out,
                                              u32 reserved) {
  (void)reserved;
  if (handle_out) *handle_out = nullptr;
  return http_not_supported("HttpCreateHttpHandle");
}
u32 TRT_GUEST_ABI trt_ns_HttpCreateRequestQueue(u32 version, const u16* name,
                                                void* security, u32 flags,
                                                void** handle_out) {
  (void)version;
  (void)name;
  (void)security;
  (void)flags;
  if (handle_out) *handle_out = nullptr;
  return http_not_supported("HttpCreateRequestQueue");
}
u32 TRT_GUEST_ABI trt_ns_HttpCloseRequestQueue(void* handle) {
  (void)handle;
  return http_invalid_handle("HttpCloseRequestQueue");
}
u32 TRT_GUEST_ABI trt_ns_HttpCreateServerSession(u32 version, u64* id_out,
                                                 u32 reserved) {
  (void)version;
  (void)reserved;
  if (id_out) *id_out = 0;
  return http_not_supported("HttpCreateServerSession");
}
u32 TRT_GUEST_ABI trt_ns_HttpCloseServerSession(u64 id) {
  (void)id;
  return http_invalid_parameter("HttpCloseServerSession");
}
u32 TRT_GUEST_ABI trt_ns_HttpCreateUrlGroup(u64 session_id, u64* id_out,
                                            u32 reserved) {
  (void)session_id;
  (void)reserved;
  if (id_out) *id_out = 0;
  return http_not_supported("HttpCreateUrlGroup");
}
u32 TRT_GUEST_ABI trt_ns_HttpCloseUrlGroup(u64 id) {
  (void)id;
  return http_invalid_parameter("HttpCloseUrlGroup");
}
u32 TRT_GUEST_ABI trt_ns_HttpAddUrlToUrlGroup(u64 group_id, const u16* url,
                                              u64 context, u32 reserved) {
  (void)group_id;
  (void)url;
  (void)context;
  (void)reserved;
  return http_invalid_parameter("HttpAddUrlToUrlGroup");
}
u32 TRT_GUEST_ABI trt_ns_HttpRemoveUrlFromUrlGroup(u64 group_id,
                                                   const u16* url, u32 flags) {
  (void)group_id;
  (void)url;
  (void)flags;
  return http_invalid_parameter("HttpRemoveUrlFromUrlGroup");
}
u32 TRT_GUEST_ABI trt_ns_HttpReceiveHttpRequest(void* queue, u64 request_id,
                                                u32 flags, void* request,
                                                u32 size, u32* bytes_out,
                                                void* overlapped) {
  (void)queue;
  (void)request_id;
  (void)flags;
  (void)request;
  (void)size;
  (void)overlapped;
  if (bytes_out) *bytes_out = 0;
  return http_not_supported("HttpReceiveHttpRequest");
}
u32 TRT_GUEST_ABI trt_ns_HttpSendHttpResponse(void* queue, u64 request_id,
                                              u32 flags, void* response,
                                              void* cache_policy,
                                              u32* bytes_out, void* reserved1,
                                              u32 reserved2, void* overlapped,
                                              void* log_data) {
  (void)queue;
  (void)request_id;
  (void)flags;
  (void)response;
  (void)cache_policy;
  (void)reserved1;
  (void)reserved2;
  (void)overlapped;
  (void)log_data;
  if (bytes_out) *bytes_out = 0;
  return http_not_supported("HttpSendHttpResponse");
}
u32 TRT_GUEST_ABI trt_ns_HttpCancelHttpRequest(void* queue, u64 request_id,
                                               void* overlapped) {
  (void)queue;
  (void)request_id;
  (void)overlapped;
  return http_invalid_handle("HttpCancelHttpRequest");
}
u32 TRT_GUEST_ABI trt_ns_HttpWaitForDisconnect(void* queue, u64 connection_id,
                                               void* overlapped) {
  (void)queue;
  (void)connection_id;
  (void)overlapped;
  return http_invalid_handle("HttpWaitForDisconnect");
}
u32 TRT_GUEST_ABI trt_ns_HttpSetUrlGroupProperty(u64 group_id, u32 property,
                                                 void* info, u32 length) {
  (void)group_id;
  (void)property;
  (void)info;
  (void)length;
  return http_invalid_parameter("HttpSetUrlGroupProperty");
}
u32 TRT_GUEST_ABI trt_ns_HttpQueryUrlGroupProperty(u64 group_id, u32 property,
                                                   void* info, u32 length,
                                                   u32* return_length) {
  (void)group_id;
  (void)property;
  (void)info;
  (void)length;
  if (return_length) *return_length = 0;
  return http_invalid_parameter("HttpQueryUrlGroupProperty");
}
u32 TRT_GUEST_ABI trt_ns_HttpSetServerSessionProperty(u64 session_id,
                                                      u32 property, void* info,
                                                      u32 length) {
  (void)session_id;
  (void)property;
  (void)info;
  (void)length;
  return http_invalid_parameter("HttpSetServerSessionProperty");
}
u32 TRT_GUEST_ABI trt_ns_HttpQueryServerSessionProperty(u64 session_id,
                                                        u32 property,
                                                        void* info, u32 length,
                                                        u32* return_length) {
  (void)session_id;
  (void)property;
  (void)info;
  (void)length;
  if (return_length) *return_length = 0;
  return http_invalid_parameter("HttpQueryServerSessionProperty");
}
u32 TRT_GUEST_ABI trt_ns_HttpSetRequestQueueProperty(void* queue, u32 property,
                                                     void* info, u32 length) {
  (void)queue;
  (void)property;
  (void)info;
  (void)length;
  return http_invalid_handle("HttpSetRequestQueueProperty");
}
u32 TRT_GUEST_ABI trt_ns_HttpQueryRequestQueueProperty(void* queue,
                                                       u32 property, void* info,
                                                       u32 length,
                                                       u32* return_length) {
  (void)queue;
  (void)property;
  (void)info;
  (void)length;
  if (return_length) *return_length = 0;
  return http_invalid_handle("HttpQueryRequestQueueProperty");
}

// ---- websocket.dll: Win32 WebSocket Protocol Component API ----
// Distinct from WinHTTP WebSocket (real, in bridge_winhttp). No
// client/server handle is created and no handshake is faked: every
// entry point returns E_NOTIMPL named, outs nulled, so a title can
// degrade to offline instead of running a silently dead service. A
// real client over guest-owned transport is slice 2, not this surface.
namespace {

i32 websocket_not_supported(const char* what) {
  return hr_fail("websocket", what, k_e_notimpl,
                 "E_NOTIMPL (websocket: Win32 WebSocket unsupported "
                 "(WinHTTP WebSocket is available))");
}

}  // namespace

i32 TRT_GUEST_ABI trt_ns_WebSocketCreateClientHandle(void* properties,
                                                     u32 property_count,
                                                     void** handle_out) {
  (void)properties;
  (void)property_count;
  if (handle_out) *handle_out = nullptr;
  return websocket_not_supported("WebSocketCreateClientHandle");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketCreateServerHandle(void* properties,
                                                     u32 property_count,
                                                     void** handle_out) {
  (void)properties;
  (void)property_count;
  if (handle_out) *handle_out = nullptr;
  return websocket_not_supported("WebSocketCreateServerHandle");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketBeginClientHandshake(
    void* handle, void* additional_headers, u32 additional_header_count,
    void* initial_headers, u32 initial_header_count, void* properties,
    u32 property_count) {
  (void)handle;
  (void)additional_headers;
  (void)additional_header_count;
  (void)initial_headers;
  (void)initial_header_count;
  (void)properties;
  (void)property_count;
  return websocket_not_supported("WebSocketBeginClientHandshake");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketEndClientHandshake(
    void* handle, u32 status_code, void* additional_headers,
    u32 additional_header_count, void* selected_extensions,
    u32 selected_extension_count, void* properties, u32 property_count) {
  (void)handle;
  (void)status_code;
  (void)additional_headers;
  (void)additional_header_count;
  (void)selected_extensions;
  (void)selected_extension_count;
  (void)properties;
  (void)property_count;
  return websocket_not_supported("WebSocketEndClientHandshake");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketBeginServerHandshake(
    void* handle, void* subprotocols, u32 subprotocol_count, void* extensions,
    u32 extension_count, void* headers, u32 header_count) {
  (void)handle;
  (void)subprotocols;
  (void)subprotocol_count;
  (void)extensions;
  (void)extension_count;
  (void)headers;
  (void)header_count;
  return websocket_not_supported("WebSocketBeginServerHandshake");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketEndServerHandshake(void* handle) {
  (void)handle;
  return websocket_not_supported("WebSocketEndServerHandshake");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketSend(void* handle, u32 buffer_type,
                                       void* buffer, void* async_context) {
  (void)handle;
  (void)buffer_type;
  (void)buffer;
  (void)async_context;
  return websocket_not_supported("WebSocketSend");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketReceive(void* handle, u32 buffer_type,
                                          void* buffer, void* async_context) {
  (void)handle;
  (void)buffer_type;
  (void)buffer;
  (void)async_context;
  return websocket_not_supported("WebSocketReceive");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketGetAction(void* handle, u32 queue,
                                            void* buffer,
                                            u32* data_transferred,
                                            u32* buffer_type, u32* action,
                                            void** action_context) {
  (void)handle;
  (void)queue;
  (void)buffer;
  if (data_transferred) *data_transferred = 0;
  if (buffer_type) *buffer_type = 0;
  if (action) *action = 0;
  if (action_context) *action_context = nullptr;
  return websocket_not_supported("WebSocketGetAction");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketCompleteAction(void* handle,
                                                 void* action_context,
                                                 u32 bytes_transferred) {
  (void)handle;
  (void)action_context;
  (void)bytes_transferred;
  return websocket_not_supported("WebSocketCompleteAction");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketAbortHandle(void* handle) {
  (void)handle;
  return websocket_not_supported("WebSocketAbortHandle");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketDeleteHandle(void* handle) {
  (void)handle;
  return websocket_not_supported("WebSocketDeleteHandle");
}
i32 TRT_GUEST_ABI trt_ns_WebSocketGetGlobalProperty(u32 property_type,
                                                    void* value, u32* size) {
  (void)property_type;
  (void)value;
  if (size) *size = 0;
  return websocket_not_supported("WebSocketGetGlobalProperty");
}

// ---- registration ----
namespace {

constexpr unsigned char k_named = TRT_IMPL_NAMED_SILENT;
constexpr unsigned char k_real = TRT_IMPL_REAL;

#define NS_NAMED(name, fn) {name, (void*)&fn, k_named}
#define NS_REAL(name, fn) {name, (void*)&fn, k_real}
#define NS_COUNT(table) (int)(sizeof(table) / sizeof(table[0]))

// Wine sensapi.spec / sensapi.h: A/W only, no undecorated export.
const trt_named_fn k_sensapi[] = {
    NS_REAL("IsNetworkAlive", trt_ns_IsNetworkAlive),
    NS_NAMED("IsDestinationReachableA", trt_ns_IsDestinationReachableA),
    NS_NAMED("IsDestinationReachableW", trt_ns_IsDestinationReachableW),
};

const trt_named_fn k_rasapi32[] = {
    NS_NAMED("RasDialA", trt_ns_RasDialA),
    NS_NAMED("RasDialW", trt_ns_RasDialW),
    NS_REAL("RasEnumConnectionsA", trt_ns_RasEnumConnectionsA),
    NS_REAL("RasEnumConnectionsW", trt_ns_RasEnumConnectionsW),
    NS_REAL("RasEnumEntriesA", trt_ns_RasEnumEntriesA),
    NS_REAL("RasEnumEntriesW", trt_ns_RasEnumEntriesW),
    NS_REAL("RasEnumDevicesA", trt_ns_RasEnumDevicesA),
    NS_REAL("RasEnumDevicesW", trt_ns_RasEnumDevicesW),
    NS_NAMED("RasGetConnectStatusA", trt_ns_RasGetConnectStatusA),
    NS_NAMED("RasGetConnectStatusW", trt_ns_RasGetConnectStatusW),
    NS_NAMED("RasHangUpA", trt_ns_RasHangUpA),
    NS_NAMED("RasHangUpW", trt_ns_RasHangUpW),
    NS_NAMED("RasGetProjectionInfoA", trt_ns_RasGetProjectionInfoA),
    NS_NAMED("RasGetProjectionInfoW", trt_ns_RasGetProjectionInfoW),
    NS_NAMED("RasGetEntryPropertiesA", trt_ns_RasGetEntryPropertiesA),
    NS_NAMED("RasGetEntryPropertiesW", trt_ns_RasGetEntryPropertiesW),
    NS_NAMED("RasValidateEntryNameA", trt_ns_RasValidateEntryNameA),
    NS_NAMED("RasValidateEntryNameW", trt_ns_RasValidateEntryNameW),
    NS_NAMED("RasGetCountryInfoA", trt_ns_RasGetCountryInfoA),
    NS_NAMED("RasGetCountryInfoW", trt_ns_RasGetCountryInfoW),
    NS_REAL("RasGetErrorStringA", trt_ns_RasGetErrorStringA),
    NS_REAL("RasGetErrorStringW", trt_ns_RasGetErrorStringW),
};

const trt_named_fn k_httpapi[] = {
    NS_NAMED("HttpInitialize", trt_ns_HttpInitialize),
    NS_NAMED("HttpTerminate", trt_ns_HttpTerminate),
    NS_NAMED("HttpCreateHttpHandle", trt_ns_HttpCreateHttpHandle),
    NS_NAMED("HttpCreateRequestQueue", trt_ns_HttpCreateRequestQueue),
    NS_NAMED("HttpCloseRequestQueue", trt_ns_HttpCloseRequestQueue),
    NS_NAMED("HttpCreateServerSession", trt_ns_HttpCreateServerSession),
    NS_NAMED("HttpCloseServerSession", trt_ns_HttpCloseServerSession),
    NS_NAMED("HttpCreateUrlGroup", trt_ns_HttpCreateUrlGroup),
    NS_NAMED("HttpCloseUrlGroup", trt_ns_HttpCloseUrlGroup),
    NS_NAMED("HttpAddUrlToUrlGroup", trt_ns_HttpAddUrlToUrlGroup),
    NS_NAMED("HttpRemoveUrlFromUrlGroup", trt_ns_HttpRemoveUrlFromUrlGroup),
    NS_NAMED("HttpReceiveHttpRequest", trt_ns_HttpReceiveHttpRequest),
    NS_NAMED("HttpSendHttpResponse", trt_ns_HttpSendHttpResponse),
    NS_NAMED("HttpCancelHttpRequest", trt_ns_HttpCancelHttpRequest),
    NS_NAMED("HttpWaitForDisconnect", trt_ns_HttpWaitForDisconnect),
    NS_NAMED("HttpSetUrlGroupProperty", trt_ns_HttpSetUrlGroupProperty),
    NS_NAMED("HttpQueryUrlGroupProperty", trt_ns_HttpQueryUrlGroupProperty),
    NS_NAMED("HttpSetServerSessionProperty",
             trt_ns_HttpSetServerSessionProperty),
    NS_NAMED("HttpQueryServerSessionProperty",
             trt_ns_HttpQueryServerSessionProperty),
    NS_NAMED("HttpSetRequestQueueProperty",
             trt_ns_HttpSetRequestQueueProperty),
    NS_NAMED("HttpQueryRequestQueueProperty",
             trt_ns_HttpQueryRequestQueueProperty),
};

const trt_named_fn k_websocket[] = {
    NS_NAMED("WebSocketCreateClientHandle",
             trt_ns_WebSocketCreateClientHandle),
    NS_NAMED("WebSocketCreateServerHandle",
             trt_ns_WebSocketCreateServerHandle),
    NS_NAMED("WebSocketBeginClientHandshake",
             trt_ns_WebSocketBeginClientHandshake),
    NS_NAMED("WebSocketEndClientHandshake",
             trt_ns_WebSocketEndClientHandshake),
    NS_NAMED("WebSocketBeginServerHandshake",
             trt_ns_WebSocketBeginServerHandshake),
    NS_NAMED("WebSocketEndServerHandshake",
             trt_ns_WebSocketEndServerHandshake),
    NS_NAMED("WebSocketSend", trt_ns_WebSocketSend),
    NS_NAMED("WebSocketReceive", trt_ns_WebSocketReceive),
    NS_NAMED("WebSocketGetAction", trt_ns_WebSocketGetAction),
    NS_NAMED("WebSocketCompleteAction", trt_ns_WebSocketCompleteAction),
    NS_NAMED("WebSocketAbortHandle", trt_ns_WebSocketAbortHandle),
    NS_NAMED("WebSocketDeleteHandle", trt_ns_WebSocketDeleteHandle),
    NS_NAMED("WebSocketGetGlobalProperty",
             trt_ns_WebSocketGetGlobalProperty),
};

#undef NS_NAMED
#undef NS_REAL

std::atomic<bool> g_registered{false};

}  // namespace

int trt_bridge_register_net_services(void) {
  bool expected = false;
  if (!g_registered.compare_exchange_strong(expected, true)) return 0;
  trt_module_register("sensapi.dll", TRT_ROUTE_BUILTIN, k_sensapi,
                      NS_COUNT(k_sensapi));
  trt_module_register("rasapi32.dll", TRT_ROUTE_BUILTIN, k_rasapi32,
                      NS_COUNT(k_rasapi32));
  trt_module_register("httpapi.dll", TRT_ROUTE_BUILTIN, k_httpapi,
                      NS_COUNT(k_httpapi));
  trt_module_register("websocket.dll", TRT_ROUTE_BUILTIN, k_websocket,
                      NS_COUNT(k_websocket));
  return 0;
}

#undef NS_COUNT

}  // extern "C"
