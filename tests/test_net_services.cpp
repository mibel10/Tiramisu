// tiramisu/tests/test_net_services.cpp
// R11 slice 1 honest net services, proven offline through the
// registered exports: sensapi cached WAN-not-LAN probe (injected, no
// real external traffic), named-unknown failure, IsDestinationReachable
// named-fail with zeroed QOCINFO speeds; rasapi32 truthful-empty
// enumeration with dwSize validation, RasDial NULL connection, 623
// entry-properties, invalid-handle calls, real RasGetErrorString;
// httpapi HttpInitialize validation then ERROR_NOT_SUPPORTED with
// nulled outs, close/cancel invalid-handle; websocket E_NOTIMPL with
// nulled outs including WebSocketGetGlobalProperty. Registration of
// all 59 exports (sensapi 3 + rasapi32 22 + httpapi 21 + websocket
// 13) and x86 arity for each.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_net_services.h"

#include <stdio.h>
#include <string.h>

extern "C" u32 TRT_STDCALL trt_GetLastError(void);

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond, msg)                                        \
  do {                                                          \
    ++g_checks;                                                 \
    if (!(cond)) {                                              \
      ++g_failures;                                             \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);            \
    }                                                           \
  } while (0)

static void* resolve(const char* module, const char* symbol) {
  void* fn = trt_resolve_export(module, symbol, 0);
  CHECK(fn != nullptr, symbol);
  return fn;
}

typedef int (TRT_GUEST_ABI *fn_is_network_alive)(u32*);
typedef int (TRT_GUEST_ABI *fn_is_dest_a)(const char*, void*);
typedef int (TRT_GUEST_ABI *fn_is_dest_w)(const u16*, void*);
typedef u32 (TRT_GUEST_ABI *fn_ras_dial)(const void*, const char*, void*, u32, void*,
                           void**);
typedef u32 (TRT_GUEST_ABI *fn_ras_enum3)(void*, u32*, u32*);
typedef u32 (TRT_GUEST_ABI *fn_ras_enum_entries)(void*, const char*, void*, u32*, u32*);
typedef u32 (TRT_GUEST_ABI *fn_ras_handle_status)(void*, void*);
typedef u32 (TRT_GUEST_ABI *fn_ras_hangup)(void*);
typedef u32 (TRT_GUEST_ABI *fn_ras_projection)(void*, u32, void*, u32*);
typedef u32 (TRT_GUEST_ABI *fn_ras_entry_props)(const char*, const char*, void*, u32*,
                                  void*, u32*);
typedef u32 (TRT_GUEST_ABI *fn_ras_validate)(const char*, const char*);
typedef u32 (TRT_GUEST_ABI *fn_ras_country)(void*, u32*);
typedef u32 (TRT_GUEST_ABI *fn_ras_error_string_a)(u32, char*, u32);
typedef u32 (TRT_GUEST_ABI *fn_ras_error_string_w)(u32, u16*, u32);
typedef u32 (TRT_GUEST_ABI *fn_http_initialize)(u32, u32, void*);
typedef u32 (TRT_GUEST_ABI *fn_http_terminate)(u32, void*);
typedef u32 (TRT_GUEST_ABI *fn_http_create_handle)(void**, u32);
typedef u32 (TRT_GUEST_ABI *fn_http_create_queue)(u32, const u16*, void*, u32, void**);
typedef u32 (TRT_GUEST_ABI *fn_http_close_queue)(void*);
typedef u32 (TRT_GUEST_ABI *fn_http_create_session)(u32, u64*, u32);
typedef u32 (TRT_GUEST_ABI *fn_http_close_id)(u64);
typedef u32 (TRT_GUEST_ABI *fn_http_create_group)(u64, u64*, u32);
typedef u32 (TRT_GUEST_ABI *fn_http_add_url)(u64, const u16*, u64, u32);
typedef u32 (TRT_GUEST_ABI *fn_http_remove_url)(u64, const u16*, u32);
typedef u32 (TRT_GUEST_ABI *fn_http_receive)(void*, u64, u32, void*, u32, u32*, void*);
typedef u32 (TRT_GUEST_ABI *fn_http_send)(void*, u64, u32, void*, void*, u32*, void*, u32,
                            void*, void*);
typedef u32 (TRT_GUEST_ABI *fn_http_cancel)(void*, u64, void*);
typedef u32 (TRT_GUEST_ABI *fn_http_set_id_prop)(u64, u32, void*, u32);
typedef u32 (TRT_GUEST_ABI *fn_http_query_id_prop)(u64, u32, void*, u32, u32*);
typedef u32 (TRT_GUEST_ABI *fn_http_set_queue_prop)(void*, u32, void*, u32);
typedef u32 (TRT_GUEST_ABI *fn_http_query_queue_prop)(void*, u32, void*, u32, u32*);
typedef i32 (TRT_GUEST_ABI *fn_ws_create)(void*, u32, void**);
typedef i32 (TRT_GUEST_ABI *fn_ws_begin_client)(void*, void*, u32, void*, u32, void*, u32);
typedef i32 (TRT_GUEST_ABI *fn_ws_end_client)(void*, u32, void*, u32, void*, u32, void*,
                                u32);
typedef i32 (TRT_GUEST_ABI *fn_ws_begin_server)(void*, void*, u32, void*, u32, void*, u32);
typedef i32 (TRT_GUEST_ABI *fn_ws_handle)(void*);
typedef i32 (TRT_GUEST_ABI *fn_ws_send_recv)(void*, u32, void*, void*);
typedef i32 (TRT_GUEST_ABI *fn_ws_get_action)(void*, u32, void*, u32*, u32*, u32*, void**);
typedef i32 (TRT_GUEST_ABI *fn_ws_complete)(void*, void*, u32);
typedef i32 (TRT_GUEST_ABI *fn_ws_get_global)(u32, void*, u32*);

static const i32 k_e_notimpl = (i32)0x80004001u;

static int g_probe_calls = 0;
static int g_probe_result = 0;
static int probe_stub(void) {
  ++g_probe_calls;
  return g_probe_result;
}
static u64 g_fake_now_ms = 100000;
static u64 clock_stub(void) { return g_fake_now_ms; }

int main(void) {
  trt_bridge_register_net_services();
  trt_bridge_register_net_services();  // idempotent

  // ---- registration: all 59 names resolve, arity answers ----
  static const struct {
    const char* module;
    const char* symbol;
    int arity;  // guest stack slots (u64 params count twice)
  } k_exports[] = {
      {"sensapi.dll", "IsNetworkAlive", 1},
      {"sensapi.dll", "IsDestinationReachableA", 2},
      {"sensapi.dll", "IsDestinationReachableW", 2},
      {"rasapi32.dll", "RasDialA", 6},
      {"rasapi32.dll", "RasDialW", 6},
      {"rasapi32.dll", "RasEnumConnectionsA", 3},
      {"rasapi32.dll", "RasEnumConnectionsW", 3},
      {"rasapi32.dll", "RasEnumEntriesA", 5},
      {"rasapi32.dll", "RasEnumEntriesW", 5},
      {"rasapi32.dll", "RasEnumDevicesA", 3},
      {"rasapi32.dll", "RasEnumDevicesW", 3},
      {"rasapi32.dll", "RasGetConnectStatusA", 2},
      {"rasapi32.dll", "RasGetConnectStatusW", 2},
      {"rasapi32.dll", "RasHangUpA", 1},
      {"rasapi32.dll", "RasHangUpW", 1},
      {"rasapi32.dll", "RasGetProjectionInfoA", 4},
      {"rasapi32.dll", "RasGetProjectionInfoW", 4},
      {"rasapi32.dll", "RasGetEntryPropertiesA", 6},
      {"rasapi32.dll", "RasGetEntryPropertiesW", 6},
      {"rasapi32.dll", "RasValidateEntryNameA", 2},
      {"rasapi32.dll", "RasValidateEntryNameW", 2},
      {"rasapi32.dll", "RasGetCountryInfoA", 2},
      {"rasapi32.dll", "RasGetCountryInfoW", 2},
      {"rasapi32.dll", "RasGetErrorStringA", 3},
      {"rasapi32.dll", "RasGetErrorStringW", 3},
      {"httpapi.dll", "HttpInitialize", 3},
      {"httpapi.dll", "HttpTerminate", 2},
      {"httpapi.dll", "HttpCreateHttpHandle", 2},
      {"httpapi.dll", "HttpCreateRequestQueue", 5},
      {"httpapi.dll", "HttpCloseRequestQueue", 1},
      {"httpapi.dll", "HttpCreateServerSession", 3},
      {"httpapi.dll", "HttpCloseServerSession", 2},
      {"httpapi.dll", "HttpCreateUrlGroup", 4},
      {"httpapi.dll", "HttpCloseUrlGroup", 2},
      {"httpapi.dll", "HttpAddUrlToUrlGroup", 6},
      {"httpapi.dll", "HttpRemoveUrlFromUrlGroup", 4},
      {"httpapi.dll", "HttpReceiveHttpRequest", 8},
      {"httpapi.dll", "HttpSendHttpResponse", 11},
      {"httpapi.dll", "HttpCancelHttpRequest", 4},
      {"httpapi.dll", "HttpWaitForDisconnect", 4},
      {"httpapi.dll", "HttpSetUrlGroupProperty", 5},
      {"httpapi.dll", "HttpQueryUrlGroupProperty", 6},
      {"httpapi.dll", "HttpSetServerSessionProperty", 5},
      {"httpapi.dll", "HttpQueryServerSessionProperty", 6},
      {"httpapi.dll", "HttpSetRequestQueueProperty", 4},
      {"httpapi.dll", "HttpQueryRequestQueueProperty", 5},
      {"websocket.dll", "WebSocketCreateClientHandle", 3},
      {"websocket.dll", "WebSocketCreateServerHandle", 3},
      {"websocket.dll", "WebSocketBeginClientHandshake", 7},
      {"websocket.dll", "WebSocketEndClientHandshake", 8},
      {"websocket.dll", "WebSocketBeginServerHandshake", 7},
      {"websocket.dll", "WebSocketEndServerHandshake", 1},
      {"websocket.dll", "WebSocketSend", 4},
      {"websocket.dll", "WebSocketReceive", 4},
      {"websocket.dll", "WebSocketGetAction", 7},
      {"websocket.dll", "WebSocketCompleteAction", 3},
      {"websocket.dll", "WebSocketAbortHandle", 1},
      {"websocket.dll", "WebSocketDeleteHandle", 1},
      {"websocket.dll", "WebSocketGetGlobalProperty", 3},
  };
  CHECK(sizeof(k_exports) / sizeof(k_exports[0]) == 59, "59 exports listed");
  for (const auto& e : k_exports) {
    CHECK(trt_module_query(e.module, e.symbol) == 1, e.symbol);
    CHECK(trt_abi_arg_count(e.module, e.symbol) == e.arity, e.symbol);
  }
  // No invented exports: undecorated sensapi name and the brief's
  // nonexistent websocket property pair must not bind.
  CHECK(trt_module_query("sensapi.dll", "IsDestinationReachable") == 0,
        "no undecorated IsDestinationReachable");
  CHECK(trt_module_query("websocket.dll", "WebSocketGetHandleProperty") == 0,
        "no invented WebSocketGetHandleProperty");
  CHECK(trt_module_query("websocket.dll", "WebSocketSetHandleProperty") == 0,
        "no invented WebSocketSetHandleProperty");

  // ---- sensapi ----
  auto is_alive =
      (fn_is_network_alive)resolve("sensapi.dll", "IsNetworkAlive");
  trt_net_services_set_probe_for_test(&probe_stub);
  trt_net_services_set_clock_for_test(&clock_stub);

  CHECK(is_alive(nullptr) == 0, "IsNetworkAlive NULL flags FALSE");
  CHECK(trt_GetLastError() == 87, "IsNetworkAlive NULL flags 87");

  g_probe_result = 1;
  g_probe_calls = 0;
  u32 flags = 0xFFFFFFFFu;
  CHECK(is_alive(&flags) == 1, "IsNetworkAlive probe up TRUE");
  CHECK(flags == 0x2, "probe success is WAN (0x2), never LAN/AOL");
  CHECK(g_probe_calls == 1, "probe ran once");
  flags = 0;
  CHECK(is_alive(&flags) == 1 && flags == 0x2, "cached WAN answer");
  CHECK(g_probe_calls == 1, "second call served from cache, no re-probe");
  g_fake_now_ms += 29999;
  CHECK(is_alive(&flags) == 1, "still cached inside TTL");
  CHECK(g_probe_calls == 1, "no re-probe inside TTL");
  g_probe_result = 0;
  g_fake_now_ms += 2;  // past the 30 s TTL
  flags = 0xFFFFFFFFu;
  CHECK(is_alive(&flags) == 0, "probe failure FALSE after TTL expiry");
  CHECK(g_probe_calls == 2, "probe re-ran after TTL");
  CHECK(flags == 0, "probe failure flags=0");
  CHECK(trt_GetLastError() == 50,
        "probe failure named unknown ERROR_NOT_SUPPORTED");
  CHECK(is_alive(&flags) == 0 && g_probe_calls == 2,
        "failure answer cached too");

  auto dest_a =
      (fn_is_dest_a)resolve("sensapi.dll", "IsDestinationReachableA");
  auto dest_w =
      (fn_is_dest_w)resolve("sensapi.dll", "IsDestinationReachableW");
  u32 qoc[4] = {16, 7, 1000000, 2000000};
  CHECK(dest_a("example.com", qoc) == 0, "IsDestinationReachableA FALSE");
  CHECK(trt_GetLastError() == 50, "IsDestinationReachableA NOT_SUPPORTED");
  CHECK(qoc[0] == 16 && qoc[1] == 0 && qoc[2] == 0 && qoc[3] == 0,
        "QOCINFO flags/speeds zeroed, dwSize preserved");
  const u16 wide_dest[] = {'e', 'x', 'a', 'm', 'p', 'l', 'e', 0};
  qoc[1] = qoc[2] = qoc[3] = 9;
  CHECK(dest_w(wide_dest, qoc) == 0, "IsDestinationReachableW FALSE");
  CHECK(qoc[1] == 0 && qoc[2] == 0 && qoc[3] == 0,
        "QOCINFO zeroed (W)");
  CHECK(dest_a(nullptr, nullptr) == 0 && trt_GetLastError() == 87,
        "IsDestinationReachableA NULL dest 87");

  trt_net_services_set_probe_for_test(nullptr);
  trt_net_services_set_clock_for_test(nullptr);

  // ---- rasapi32 ----
  auto ras_dial = (fn_ras_dial)resolve("rasapi32.dll", "RasDialA");
  void* conn = (void*)(uintptr_t)0xDEAD;
  CHECK(ras_dial(nullptr, nullptr, nullptr, 0, nullptr, &conn) == 50,
        "RasDial ERROR_NOT_SUPPORTED");
  CHECK(conn == nullptr, "RasDial conn_out NULL, never a fake HRASCONN");

  auto enum_conn =
      (fn_ras_enum3)resolve("rasapi32.dll", "RasEnumConnectionsA");
  auto enum_entries =
      (fn_ras_enum_entries)resolve("rasapi32.dll", "RasEnumEntriesW");
  auto enum_devices =
      (fn_ras_enum3)resolve("rasapi32.dll", "RasEnumDevicesA");
  u32 entry_buf[256];
  memset(entry_buf, 0, sizeof(entry_buf));
  entry_buf[0] = 464;  // plausible RASCONN dwSize
  u32 cb = sizeof(entry_buf), count = 99;
  CHECK(enum_conn(entry_buf, &cb, &count) == 0, "RasEnumConnections empty");
  CHECK(cb == 0 && count == 0, "RasEnumConnections cb/count zero");
  cb = 0;
  count = 99;
  CHECK(enum_conn(nullptr, &cb, &count) == 0 && count == 0,
        "RasEnumConnections NULL buffer truthful-empty");
  entry_buf[0] = 0;
  cb = sizeof(entry_buf);
  count = 99;
  CHECK(enum_conn(entry_buf, &cb, &count) == 632 && count == 0,
        "RasEnumConnections dwSize=0 ERROR_INVALID_SIZE");
  entry_buf[0] = sizeof(entry_buf) + 4;
  cb = sizeof(entry_buf);
  CHECK(enum_conn(entry_buf, &cb, &count) == 632,
        "RasEnumConnections dwSize>cb ERROR_INVALID_SIZE");
  entry_buf[0] = 296;
  cb = sizeof(entry_buf);
  count = 99;
  CHECK(enum_entries(nullptr, nullptr, entry_buf, &cb, &count) == 0 &&
            cb == 0 && count == 0,
        "RasEnumEntries truthful-empty");
  entry_buf[0] = 152;
  cb = sizeof(entry_buf);
  count = 99;
  CHECK(enum_devices(entry_buf, &cb, &count) == 0 && cb == 0 &&
            count == 0,
        "RasEnumDevices truthful-empty");
  CHECK(enum_conn(entry_buf, nullptr, &count) == 87,
        "RasEnumConnections NULL cb 87");

  auto connect_status =
      (fn_ras_handle_status)resolve("rasapi32.dll", "RasGetConnectStatusA");
  CHECK(connect_status(nullptr, entry_buf) == 6,
        "RasGetConnectStatus ERROR_INVALID_HANDLE");
  auto hangup = (fn_ras_hangup)resolve("rasapi32.dll", "RasHangUpW");
  CHECK(hangup(nullptr) == 6, "RasHangUp ERROR_INVALID_HANDLE");
  auto projection =
      (fn_ras_projection)resolve("rasapi32.dll", "RasGetProjectionInfoA");
  cb = 123;
  CHECK(projection(nullptr, 0, entry_buf, &cb) == 6 && cb == 0,
        "RasGetProjectionInfo invalid handle, cb zeroed");
  auto entry_props =
      (fn_ras_entry_props)resolve("rasapi32.dll", "RasGetEntryPropertiesA");
  u32 cb_props = 9, cb_dev = 9;
  CHECK(entry_props(nullptr, "entry", entry_buf, &cb_props, nullptr,
                    &cb_dev) == 623,
        "RasGetEntryProperties 623 cannot-find-phonebook-entry");
  CHECK(cb_props == 0 && cb_dev == 0, "RasGetEntryProperties outs zeroed");
  auto validate = (fn_ras_validate)resolve("rasapi32.dll",
                                           "RasValidateEntryNameA");
  CHECK(validate(nullptr, "entry") == 50,
        "RasValidateEntryName NOT_SUPPORTED");
  auto country = (fn_ras_country)resolve("rasapi32.dll", "RasGetCountryInfoW");
  cb = 9;
  CHECK(country(entry_buf, &cb) == 50 && cb == 0,
        "RasGetCountryInfo NOT_SUPPORTED, cb zeroed");

  auto err_str_a =
      (fn_ras_error_string_a)resolve("rasapi32.dll", "RasGetErrorStringA");
  auto err_str_w =
      (fn_ras_error_string_w)resolve("rasapi32.dll", "RasGetErrorStringW");
  char text[128];
  CHECK(err_str_a(50, text, sizeof(text)) == 0 &&
            strstr(text, "not supported") != nullptr,
        "RasGetErrorStringA 50 real string");
  CHECK(err_str_a(623, text, sizeof(text)) == 0 &&
            strstr(text, "phone book entry") != nullptr,
        "RasGetErrorStringA 623 real string");
  CHECK(err_str_a(632, text, sizeof(text)) == 0 &&
            strstr(text, "structure size") != nullptr,
        "RasGetErrorStringA 632 real string");
  CHECK(err_str_a(9999, text, sizeof(text)) == 87,
        "RasGetErrorStringA unknown code 87");
  CHECK(err_str_a(50, nullptr, 128) == 87, "RasGetErrorStringA NULL buf 87");
  CHECK(err_str_a(50, text, 4) == 122,
        "RasGetErrorStringA small buf ERROR_INSUFFICIENT_BUFFER");
  u16 wtext[128];
  CHECK(err_str_w(6, wtext, 128) == 0 && wtext[0] == 'T',
        "RasGetErrorStringW 6 real string");
  CHECK(err_str_w(50, wtext, 4) == 122,
        "RasGetErrorStringW small buf 122 (chars, not bytes)");

  // ---- httpapi ----
  auto http_init =
      (fn_http_initialize)resolve("httpapi.dll", "HttpInitialize");
  CHECK(http_init(2, 1, nullptr) == 50,
        "HttpInitialize 2.0/SERVER NOT_SUPPORTED");
  CHECK(http_init(1, 3, nullptr) == 50,
        "HttpInitialize 1.0/SERVER|CONFIG NOT_SUPPORTED");
  CHECK(http_init(3, 1, nullptr) == 87, "HttpInitialize bad version 87");
  CHECK(http_init(2 | (1u << 16), 1, nullptr) == 87,
        "HttpInitialize 2.1 rejected");
  CHECK(http_init(2, 0, nullptr) == 87, "HttpInitialize flags=0 87");
  CHECK(http_init(2, 4, nullptr) == 87, "HttpInitialize unknown flag 87");
  CHECK(http_init(2, 1, (void*)(uintptr_t)1) == 87,
        "HttpInitialize reserved non-NULL 87");
  auto http_term = (fn_http_terminate)resolve("httpapi.dll", "HttpTerminate");
  CHECK(http_term(1, nullptr) == 50, "HttpTerminate NOT_SUPPORTED");
  CHECK(http_term(4, nullptr) == 87, "HttpTerminate unknown flag 87");

  auto create_handle =
      (fn_http_create_handle)resolve("httpapi.dll", "HttpCreateHttpHandle");
  void* handle = (void*)(uintptr_t)0xDEAD;
  CHECK(create_handle(&handle, 0) == 50 && handle == nullptr,
        "HttpCreateHttpHandle NOT_SUPPORTED, handle nulled");
  auto create_queue =
      (fn_http_create_queue)resolve("httpapi.dll", "HttpCreateRequestQueue");
  handle = (void*)(uintptr_t)0xDEAD;
  CHECK(create_queue(2, nullptr, nullptr, 0, &handle) == 50 &&
            handle == nullptr,
        "HttpCreateRequestQueue NOT_SUPPORTED, never fake listening");
  auto close_queue =
      (fn_http_close_queue)resolve("httpapi.dll", "HttpCloseRequestQueue");
  CHECK(close_queue(nullptr) == 6, "HttpCloseRequestQueue invalid handle");
  auto create_session = (fn_http_create_session)resolve(
      "httpapi.dll", "HttpCreateServerSession");
  u64 id = 0xDEAD;
  CHECK(create_session(2, &id, 0) == 50 && id == 0,
        "HttpCreateServerSession NOT_SUPPORTED, id zeroed");
  auto close_session =
      (fn_http_close_id)resolve("httpapi.dll", "HttpCloseServerSession");
  CHECK(close_session(123) == 87, "HttpCloseServerSession invalid param");
  auto create_group =
      (fn_http_create_group)resolve("httpapi.dll", "HttpCreateUrlGroup");
  id = 0xDEAD;
  CHECK(create_group(1, &id, 0) == 50 && id == 0,
        "HttpCreateUrlGroup NOT_SUPPORTED, id zeroed");
  auto close_group =
      (fn_http_close_id)resolve("httpapi.dll", "HttpCloseUrlGroup");
  CHECK(close_group(123) == 87, "HttpCloseUrlGroup invalid param");
  auto add_url =
      (fn_http_add_url)resolve("httpapi.dll", "HttpAddUrlToUrlGroup");
  CHECK(add_url(1, nullptr, 0, 0) == 87, "HttpAddUrlToUrlGroup 87");
  auto remove_url =
      (fn_http_remove_url)resolve("httpapi.dll", "HttpRemoveUrlFromUrlGroup");
  CHECK(remove_url(1, nullptr, 0) == 87, "HttpRemoveUrlFromUrlGroup 87");
  auto receive =
      (fn_http_receive)resolve("httpapi.dll", "HttpReceiveHttpRequest");
  u32 bytes = 99;
  CHECK(receive(nullptr, 0, 0, entry_buf, sizeof(entry_buf), &bytes,
                nullptr) == 50 &&
            bytes == 0,
        "HttpReceiveHttpRequest NOT_SUPPORTED, bytes zeroed");
  auto send = (fn_http_send)resolve("httpapi.dll", "HttpSendHttpResponse");
  bytes = 99;
  CHECK(send(nullptr, 0, 0, entry_buf, nullptr, &bytes, nullptr, 0, nullptr,
             nullptr) == 50 &&
            bytes == 0,
        "HttpSendHttpResponse NOT_SUPPORTED, bytes zeroed");
  auto cancel =
      (fn_http_cancel)resolve("httpapi.dll", "HttpCancelHttpRequest");
  CHECK(cancel(nullptr, 0, nullptr) == 6,
        "HttpCancelHttpRequest invalid handle");
  auto wait = (fn_http_cancel)resolve("httpapi.dll", "HttpWaitForDisconnect");
  CHECK(wait(nullptr, 0, nullptr) == 6,
        "HttpWaitForDisconnect invalid handle");
  auto set_group_prop = (fn_http_set_id_prop)resolve(
      "httpapi.dll", "HttpSetUrlGroupProperty");
  CHECK(set_group_prop(1, 0, entry_buf, 4) == 87,
        "HttpSetUrlGroupProperty 87");
  auto query_group_prop = (fn_http_query_id_prop)resolve(
      "httpapi.dll", "HttpQueryUrlGroupProperty");
  u32 ret_len = 99;
  CHECK(query_group_prop(1, 0, entry_buf, 4, &ret_len) == 87 &&
            ret_len == 0,
        "HttpQueryUrlGroupProperty 87, length zeroed");
  auto set_session_prop = (fn_http_set_id_prop)resolve(
      "httpapi.dll", "HttpSetServerSessionProperty");
  CHECK(set_session_prop(1, 0, entry_buf, 4) == 87,
        "HttpSetServerSessionProperty 87");
  auto query_session_prop = (fn_http_query_id_prop)resolve(
      "httpapi.dll", "HttpQueryServerSessionProperty");
  ret_len = 99;
  CHECK(query_session_prop(1, 0, entry_buf, 4, &ret_len) == 87 &&
            ret_len == 0,
        "HttpQueryServerSessionProperty 87, length zeroed");
  auto set_queue_prop = (fn_http_set_queue_prop)resolve(
      "httpapi.dll", "HttpSetRequestQueueProperty");
  CHECK(set_queue_prop(nullptr, 0, entry_buf, 4) == 6,
        "HttpSetRequestQueueProperty invalid handle");
  auto query_queue_prop = (fn_http_query_queue_prop)resolve(
      "httpapi.dll", "HttpQueryRequestQueueProperty");
  ret_len = 99;
  CHECK(query_queue_prop(nullptr, 0, entry_buf, 4, &ret_len) == 6 &&
            ret_len == 0,
        "HttpQueryRequestQueueProperty invalid handle, length zeroed");

  // ---- websocket ----
  auto ws_create_client =
      (fn_ws_create)resolve("websocket.dll", "WebSocketCreateClientHandle");
  handle = (void*)(uintptr_t)0xDEAD;
  CHECK(ws_create_client(nullptr, 0, &handle) == k_e_notimpl &&
            handle == nullptr,
        "WebSocketCreateClientHandle E_NOTIMPL, handle nulled");
  auto ws_create_server =
      (fn_ws_create)resolve("websocket.dll", "WebSocketCreateServerHandle");
  handle = (void*)(uintptr_t)0xDEAD;
  CHECK(ws_create_server(nullptr, 0, &handle) == k_e_notimpl &&
            handle == nullptr,
        "WebSocketCreateServerHandle E_NOTIMPL, handle nulled");
  auto ws_begin_client = (fn_ws_begin_client)resolve(
      "websocket.dll", "WebSocketBeginClientHandshake");
  CHECK(ws_begin_client(nullptr, nullptr, 0, nullptr, 0, nullptr, 0) ==
            k_e_notimpl,
        "WebSocketBeginClientHandshake E_NOTIMPL, no fake handshake");
  auto ws_end_client = (fn_ws_end_client)resolve(
      "websocket.dll", "WebSocketEndClientHandshake");
  CHECK(ws_end_client(nullptr, 101, nullptr, 0, nullptr, 0, nullptr, 0) ==
            k_e_notimpl,
        "WebSocketEndClientHandshake E_NOTIMPL");
  auto ws_begin_server = (fn_ws_begin_server)resolve(
      "websocket.dll", "WebSocketBeginServerHandshake");
  CHECK(ws_begin_server(nullptr, nullptr, 0, nullptr, 0, nullptr, 0) ==
            k_e_notimpl,
        "WebSocketBeginServerHandshake E_NOTIMPL");
  auto ws_end_server =
      (fn_ws_handle)resolve("websocket.dll", "WebSocketEndServerHandshake");
  CHECK(ws_end_server(nullptr) == k_e_notimpl,
        "WebSocketEndServerHandshake E_NOTIMPL");
  auto ws_send = (fn_ws_send_recv)resolve("websocket.dll", "WebSocketSend");
  CHECK(ws_send(nullptr, 0, nullptr, nullptr) == k_e_notimpl,
        "WebSocketSend E_NOTIMPL");
  auto ws_recv =
      (fn_ws_send_recv)resolve("websocket.dll", "WebSocketReceive");
  CHECK(ws_recv(nullptr, 0, nullptr, nullptr) == k_e_notimpl,
        "WebSocketReceive E_NOTIMPL");
  auto ws_get_action =
      (fn_ws_get_action)resolve("websocket.dll", "WebSocketGetAction");
  u32 transferred = 9, buffer_type = 9, action = 9;
  void* action_context = (void*)(uintptr_t)0xDEAD;
  CHECK(ws_get_action(nullptr, 0, nullptr, &transferred, &buffer_type,
                      &action, &action_context) == k_e_notimpl &&
            transferred == 0 && buffer_type == 0 && action == 0 &&
            action_context == nullptr,
        "WebSocketGetAction E_NOTIMPL, outs zeroed/nulled");
  auto ws_complete =
      (fn_ws_complete)resolve("websocket.dll", "WebSocketCompleteAction");
  CHECK(ws_complete(nullptr, nullptr, 0) == k_e_notimpl,
        "WebSocketCompleteAction E_NOTIMPL");
  auto ws_abort =
      (fn_ws_handle)resolve("websocket.dll", "WebSocketAbortHandle");
  CHECK(ws_abort(nullptr) == k_e_notimpl, "WebSocketAbortHandle E_NOTIMPL");
  auto ws_delete =
      (fn_ws_handle)resolve("websocket.dll", "WebSocketDeleteHandle");
  CHECK(ws_delete(nullptr) == k_e_notimpl, "WebSocketDeleteHandle E_NOTIMPL");
  auto ws_get_global =
      (fn_ws_get_global)resolve("websocket.dll", "WebSocketGetGlobalProperty");
  u32 prop_size = 99;
  CHECK(ws_get_global(0, entry_buf, &prop_size) == k_e_notimpl &&
            prop_size == 0,
        "WebSocketGetGlobalProperty E_NOTIMPL, size zeroed");

  printf("test_net_services: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
