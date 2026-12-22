// tiramisu/tests/test_net_services.cpp
// R11 slice 1 honest net services, proven offline through the
// registered exports: sensapi cached WAN-not-LAN probe (injected, no
// real external traffic), named-unknown failure, IsDestinationReachable
// named-fail with zeroed QOCINFO speeds; rasapi32 truthful-empty
// enumeration with dwSize validation, RasDial NULL connection, 623
// entry-properties, invalid-handle calls, real RasGetErrorString;
// httpapi real loopback HTTP/1.1 server (sessions/groups/queues,
// URL registration incl. port-in-use, GET/POST/chunked parsing,
// COPY_BODY + entity-body streaming, byte-exact responses,
// keep-alive/close, stack 404/503, MORE_DATA re-receive, cancel,
// shutdown wake, v1 AddUrl, port release); websocket E_NOTIMPL with
// nulled outs including WebSocketGetGlobalProperty. Registration of
// all 64 exports (sensapi 3 + rasapi32 22 + httpapi 26 + websocket
// 13) and x86 arity for each.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_net_services.h"

#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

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


// ---- httpapi test helpers: guest struct mirrors + loopback client ----
typedef u32 (TRT_GUEST_ABI *fn_http_add_url_v1)(void*, const u16*, void*);
typedef u32 (TRT_GUEST_ABI *fn_http_remove_url_v1)(void*, const u16*);
typedef u32 (TRT_GUEST_ABI *fn_http_receive_body)(void*, u64, u32, void*,
                                                  u32, u32*, void*);
typedef u32 (TRT_GUEST_ABI *fn_http_send_body)(void*, u64, u32, u16, void*,
                                               u32*, void*, void*);

struct TestKnownHeader {
  u16 raw_value_length;
  const char* p_raw_value;
};
struct TestUnknownHeader {
  u16 name_length;
  u16 raw_value_length;
  const char* p_name;
  const char* p_raw_value;
};
struct TestCookedUrl {
  u16 full_url_length, host_length, abs_path_length, query_string_length;
  const u16* p_full_url;
  const u16* p_host;
  const u16* p_abs_path;
  const u16* p_query_string;
};
struct TestDataChunk {
  u32 data_chunk_type;
  union {
    struct {
      void* p_buffer;
      u32 buffer_length;
    } from_memory;
    struct {
      u64 starting_offset;
      u64 length;
      void* file_handle;
    } from_file_handle;
  };
};
struct TestRequestV2 {
  struct {
    u32 flags;
    u64 connection_id;
    u64 request_id;
    u64 url_context;
    u16 version_major, version_minor;
    i32 verb;
    u16 unknown_verb_length, raw_url_length;
    const char* p_unknown_verb;
    const char* p_raw_url;
    TestCookedUrl cooked_url;
    struct {
      void* p_remote_address;
      void* p_local_address;
    } address;
    struct {
      u16 unknown_header_count;
      TestUnknownHeader* p_unknown_headers;
      u16 trailer_count;
      TestUnknownHeader* p_trailers;
      TestKnownHeader known_headers[41];
    } headers;
    u64 bytes_received;
    u16 entity_chunk_count;
    TestDataChunk* p_entity_chunks;
    u64 raw_connection_id;
    void* p_ssl_info;
  } base;
  u16 request_info_count;
  void* p_request_info;
};
struct TestResponseV2 {
  struct {
    u32 flags;
    u16 version_major, version_minor;
    u16 status_code;
    u16 reason_length;
    const char* p_reason;
    struct {
      u16 unknown_header_count;
      TestUnknownHeader* p_unknown_headers;
      u16 trailer_count;
      TestUnknownHeader* p_trailers;
      TestKnownHeader known_headers[30];
    } headers;
    u16 entity_chunk_count;
    TestDataChunk* p_entity_chunks;
  } base;
  u16 response_info_count;
  void* p_response_info;
};
static_assert(sizeof(TestRequestV2) == 864, "HTTP_REQUEST_V2 x64");
static_assert(sizeof(TestResponseV2) == 568, "HTTP_RESPONSE_V2 x64");

static std::vector<u16> wide_of(const std::string& s) {
  std::vector<u16> out;
  for (char c : s) out.push_back((u16)(unsigned char)c);
  out.push_back(0);
  return out;
}
static bool wide_eq(const u16* p, u16 length_bytes, const char* expect) {
  if (!p) return false;
  const size_t n = strlen(expect);
  if (length_bytes != n * 2) return false;
  for (size_t i = 0; i < n; ++i)
    if (p[i] != (u16)(unsigned char)expect[i]) return false;
  return true;
}
static void set_known(TestResponseV2* resp, int id, const char* value) {
  resp->base.headers.known_headers[id].raw_value_length =
      (u16)strlen(value);
  resp->base.headers.known_headers[id].p_raw_value = value;
}
static int pick_free_port(void) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  int port = -1;
  if (bind(fd, (sockaddr*)&addr, sizeof(addr)) == 0) {
    socklen_t len = sizeof(addr);
    if (getsockname(fd, (sockaddr*)&addr, &len) == 0)
      port = ntohs(addr.sin_port);
  }
  close(fd);
  return port;
}
static int connect_client(int port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons((u16)port);
  if (connect(fd, (sockaddr*)&addr, sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  return fd;
}
static bool send_all_client(int fd, const std::string& data) {
  size_t sent = 0;
  while (sent < data.size()) {
    const int n =
        (int)send(fd, data.data() + sent, data.size() - sent, 0);
    if (n <= 0) return false;
    sent += (size_t)n;
  }
  return true;
}
static bool read_exact(int fd, const std::string& expected) {
  std::string got;
  while (got.size() < expected.size()) {
    char buf[4096];
    const int n = (int)recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    got.append(buf, (size_t)n);
  }
  if (got != expected)
    printf("wire mismatch:\n  got:      %s\n  expected: %s\n",
           got.c_str(), expected.c_str());
  return got == expected;
}

int main(void) {
  trt_bridge_register_net_services();
  trt_bridge_register_net_services();  // idempotent

  // ---- registration: all 64 names resolve, arity answers ----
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
      {"httpapi.dll", "HttpShutdownRequestQueue", 1},
      {"httpapi.dll", "HttpAddUrl", 3},
      {"httpapi.dll", "HttpRemoveUrl", 2},
      {"httpapi.dll", "HttpReceiveRequestEntityBody", 8},
      {"httpapi.dll", "HttpSendResponseEntityBody", 9},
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
  CHECK(sizeof(k_exports) / sizeof(k_exports[0]) == 64, "64 exports listed");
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

  // ---- httpapi: real loopback HTTP/1.1 server ----
  // Clients are plain sockets this test runs itself, bound to
  // 127.0.0.1 ephemeral ports only; no external network.
  auto http_init =
      (fn_http_initialize)resolve("httpapi.dll", "HttpInitialize");
  auto http_term = (fn_http_terminate)resolve("httpapi.dll", "HttpTerminate");
  auto create_handle =
      (fn_http_create_handle)resolve("httpapi.dll", "HttpCreateHttpHandle");
  auto create_queue =
      (fn_http_create_queue)resolve("httpapi.dll", "HttpCreateRequestQueue");
  auto close_queue =
      (fn_http_close_queue)resolve("httpapi.dll", "HttpCloseRequestQueue");
  auto shutdown_queue = (fn_http_close_queue)resolve(
      "httpapi.dll", "HttpShutdownRequestQueue");
  auto create_session = (fn_http_create_session)resolve(
      "httpapi.dll", "HttpCreateServerSession");
  auto close_session =
      (fn_http_close_id)resolve("httpapi.dll", "HttpCloseServerSession");
  auto create_group =
      (fn_http_create_group)resolve("httpapi.dll", "HttpCreateUrlGroup");
  auto close_group =
      (fn_http_close_id)resolve("httpapi.dll", "HttpCloseUrlGroup");
  auto add_url =
      (fn_http_add_url)resolve("httpapi.dll", "HttpAddUrlToUrlGroup");
  auto remove_url =
      (fn_http_remove_url)resolve("httpapi.dll", "HttpRemoveUrlFromUrlGroup");
  auto add_url_v1 =
      (fn_http_add_url_v1)resolve("httpapi.dll", "HttpAddUrl");
  auto remove_url_v1 =
      (fn_http_remove_url_v1)resolve("httpapi.dll", "HttpRemoveUrl");
  auto receive =
      (fn_http_receive)resolve("httpapi.dll", "HttpReceiveHttpRequest");
  auto receive_body = (fn_http_receive_body)resolve(
      "httpapi.dll", "HttpReceiveRequestEntityBody");
  auto send = (fn_http_send)resolve("httpapi.dll", "HttpSendHttpResponse");
  auto send_body = (fn_http_send_body)resolve(
      "httpapi.dll", "HttpSendResponseEntityBody");
  auto cancel =
      (fn_http_cancel)resolve("httpapi.dll", "HttpCancelHttpRequest");
  auto wait = (fn_http_cancel)resolve("httpapi.dll", "HttpWaitForDisconnect");
  auto set_group_prop = (fn_http_set_id_prop)resolve(
      "httpapi.dll", "HttpSetUrlGroupProperty");
  auto query_group_prop = (fn_http_query_id_prop)resolve(
      "httpapi.dll", "HttpQueryUrlGroupProperty");
  auto set_session_prop = (fn_http_set_id_prop)resolve(
      "httpapi.dll", "HttpSetServerSessionProperty");
  auto query_session_prop = (fn_http_query_id_prop)resolve(
      "httpapi.dll", "HttpQueryServerSessionProperty");
  auto set_queue_prop = (fn_http_set_queue_prop)resolve(
      "httpapi.dll", "HttpSetRequestQueueProperty");
  auto query_queue_prop = (fn_http_query_queue_prop)resolve(
      "httpapi.dll", "HttpQueryRequestQueueProperty");

  // Validation + initialize refcount/teardown.
  CHECK(http_init(3, 1, nullptr) == 87, "HttpInitialize bad version 87");
  CHECK(http_init(2 | (1u << 16), 1, nullptr) == 87,
        "HttpInitialize 2.1 rejected");
  CHECK(http_init(2, 0, nullptr) == 87, "HttpInitialize flags=0 87");
  CHECK(http_init(2, 4, nullptr) == 87, "HttpInitialize unknown flag 87");
  CHECK(http_init(2, 1, (void*)(uintptr_t)1) == 87,
        "HttpInitialize reserved non-NULL 87");
  CHECK(http_term(1, nullptr) == 87,
        "HttpTerminate without initialize 87");
  void* handle = (void*)(uintptr_t)0xDEAD;
  CHECK(create_queue(2, nullptr, nullptr, 0, &handle) == 87 &&
            handle == nullptr,
        "HttpCreateRequestQueue before initialize 87, handle nulled");
  CHECK(http_init(2, 1, nullptr) == 0, "HttpInitialize 2.0/SERVER ok");
  CHECK(http_init(1, 3, nullptr) == 0,
        "HttpInitialize second reference ok");
  CHECK(http_term(1, nullptr) == 0, "HttpTerminate one reference ok");
  u64 session_id = 0;
  CHECK(create_session(2, &session_id, 0) == 0 && session_id != 0,
        "session still creatable with one SERVER reference left");
  CHECK(close_session(session_id) == 0, "close session ok");
  CHECK(http_term(3, nullptr) == 0,
        "HttpTerminate last references (teardown) ok");
  CHECK(http_term(1, nullptr) == 87, "HttpTerminate past zero 87");
  CHECK(http_init(2, 1, nullptr) == 0, "HttpInitialize again ok");

  // Queue/session/group creation and binding.
  const auto queue_name = wide_of("tiramisu-test-queue");
  void* queue = nullptr;
  CHECK(create_queue(2, queue_name.data(), nullptr, 0, &queue) == 0 &&
            queue != nullptr,
        "HttpCreateRequestQueue named ok");
  void* queue_again = nullptr;
  CHECK(create_queue(2, queue_name.data(), nullptr, 0, &queue_again) == 183 &&
            queue_again == nullptr,
        "duplicate named queue ERROR_ALREADY_EXISTS");
  CHECK(create_queue(2, queue_name.data(), nullptr, 1, &queue_again) == 0 &&
            queue_again == queue,
        "OPEN_EXISTING returns the same queue handle");
  const auto missing_name = wide_of("tiramisu-no-such-queue");
  CHECK(create_queue(2, missing_name.data(), nullptr, 1, &queue_again) == 2,
        "OPEN_EXISTING missing queue ERROR_FILE_NOT_FOUND");
  CHECK(create_session(1, &session_id, 0) == 87 && session_id == 0,
        "HttpCreateServerSession version 1.0 rejected");
  CHECK(create_session(2, &session_id, 0) == 0 && session_id != 0,
        "HttpCreateServerSession ok");
  u64 group_id = 0;
  CHECK(create_group(session_id, &group_id, 0) == 0 && group_id != 0,
        "HttpCreateUrlGroup ok");
  u64 bogus_id = 0;
  CHECK(create_group(0xDEAD, &bogus_id, 0) == 87 && bogus_id == 0,
        "HttpCreateUrlGroup bogus session 87");
  CHECK(close_session(0xDEAD) == 87, "HttpCloseServerSession bogus 87");
  CHECK(close_group(0xDEAD) == 87, "HttpCloseUrlGroup bogus 87");
  struct BindingInfo {
    u32 flags;
    u32 pad;
    void* queue_handle;
  } binding{1, 0, queue};
  CHECK(set_group_prop(group_id, 7, &binding, sizeof(binding)) == 0,
        "bind URL group to queue ok");
  BindingInfo binding_out{0, 0, nullptr};
  u32 ret_len = 0;
  CHECK(query_group_prop(group_id, 7, &binding_out, sizeof(binding_out),
                         &ret_len) == 0 &&
            binding_out.flags == 1 && binding_out.queue_handle == queue &&
            ret_len == sizeof(binding_out),
        "query binding returns queue handle");
  CHECK(query_session_prop(session_id, 7, &binding_out, sizeof(binding_out),
                           &ret_len) == 87,
        "binding property on session 87");

  // URL registration on a loopback ephemeral port.
  const int port = pick_free_port();
  CHECK(port > 0, "picked a free loopback port");
  const std::string app_url =
      "http://127.0.0.1:" + std::to_string(port) + "/app/";
  const auto app_url_w = wide_of(app_url);
  CHECK(add_url(group_id, app_url_w.data(), 0xC0FFEE, 0) == 0,
        "HttpAddUrlToUrlGroup binds+listens ok");
  CHECK(add_url(group_id, app_url_w.data(), 0, 0) == 183,
        "duplicate URL prefix ERROR_ALREADY_EXISTS");
  const auto https_url_w =
      wide_of("https://127.0.0.1:" + std::to_string(port) + "/app/");
  CHECK(add_url(group_id, https_url_w.data(), 0, 0) == 50,
        "https URL parked ERROR_NOT_SUPPORTED");
  const auto bad_url_w = wide_of("ftp://127.0.0.1/app/");
  CHECK(add_url(group_id, bad_url_w.data(), 0, 0) == 87,
        "non-http URL 87");
  // Port in use by someone else fails named, never fake-listens.
  const int held = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in held_addr{};
  held_addr.sin_family = AF_INET;
  held_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  held_addr.sin_port = 0;
  CHECK(bind(held, (sockaddr*)&held_addr, sizeof(held_addr)) == 0 &&
            listen(held, 4) == 0,
        "test holds a listening socket");
  socklen_t held_len = sizeof(held_addr);
  getsockname(held, (sockaddr*)&held_addr, &held_len);
  const int held_port = ntohs(held_addr.sin_port);
  const auto held_url_w =
      wide_of("http://127.0.0.1:" + std::to_string(held_port) + "/other/");
  CHECK(add_url(group_id, held_url_w.data(), 0, 0) == 183,
        "port in use ERROR_ALREADY_EXISTS, not fake listening");
  close(held);
  CHECK(add_url(group_id, held_url_w.data(), 0, 0) == 0,
        "same URL registers once the port is free");
  CHECK(remove_url(group_id, held_url_w.data(), 0) == 0,
        "HttpRemoveUrlFromUrlGroup ok");
  CHECK(remove_url(group_id, held_url_w.data(), 0) == 2,
        "remove unregistered URL ERROR_FILE_NOT_FOUND");

  static char request_buf[16384];
  u32 bytes = 0;
  auto* req = (TestRequestV2*)request_buf;

  // GET with headers: fields come from bytes actually parsed.
  int client = connect_client(port);
  CHECK(client >= 0, "client connects to the real listener");
  const std::string get_req =
      "GET /app/hello?x=1 HTTP/1.1\r\nHost: 127.0.0.1:" +
      std::to_string(port) +
      "\r\nUser-Agent: test-agent\r\nAccept: text/plain\r\n"
      "X-Custom: abc\r\n\r\n";
  CHECK(send_all_client(client, get_req), "client sends GET");
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0,
        "HttpReceiveHttpRequest GET ok");
  CHECK(req->base.verb == 4, "verb GET parsed");
  CHECK(req->base.version_major == 1 && req->base.version_minor == 1,
        "version 1.1 parsed");
  CHECK(req->base.raw_url_length == strlen("/app/hello?x=1") &&
            memcmp(req->base.p_raw_url, "/app/hello?x=1",
                   req->base.raw_url_length) == 0,
        "raw URL parsed");
  CHECK(wide_eq(req->base.cooked_url.p_abs_path,
                req->base.cooked_url.abs_path_length, "/app/hello"),
        "cooked abs path parsed");
  CHECK(wide_eq(req->base.cooked_url.p_query_string,
                req->base.cooked_url.query_string_length, "?x=1"),
        "cooked query parsed");
  CHECK(req->base.url_context == 0xC0FFEE, "UrlContext from registration");
  CHECK(req->base.connection_id != 0 && req->base.request_id != 0,
        "connection/request IDs minted");
  CHECK(req->base.entity_chunk_count == 0 && req->base.flags == 0,
        "GET has no entity body");
  CHECK(req->base.headers.known_headers[28].p_raw_value &&
            strstr(req->base.headers.known_headers[28].p_raw_value,
                   "127.0.0.1") != nullptr,
        "known Host header parsed");
  CHECK(req->base.headers.known_headers[40].raw_value_length ==
                strlen("test-agent") &&
            memcmp(req->base.headers.known_headers[40].p_raw_value,
                   "test-agent", strlen("test-agent")) == 0,
        "known User-Agent header parsed");
  CHECK(req->base.headers.unknown_header_count == 1 &&
            req->base.headers.p_unknown_headers[0].name_length == 8 &&
            memcmp(req->base.headers.p_unknown_headers[0].p_name,
                   "X-Custom", 8) == 0 &&
            memcmp(req->base.headers.p_unknown_headers[0].p_raw_value,
                   "abc", 3) == 0,
        "unknown header parsed");
  const auto* remote_addr =
      (const sockaddr_in*)req->base.address.p_remote_address;
  const auto* local_addr =
      (const sockaddr_in*)req->base.address.p_local_address;
  CHECK(remote_addr && remote_addr->sin_addr.s_addr ==
                           htonl(INADDR_LOOPBACK),
        "remote address is the real client");
  CHECK(local_addr && ntohs(local_addr->sin_port) == port,
        "local address is the listening port");
  const u64 get_conn_id = req->base.connection_id;
  // Response written byte-exact.
  TestResponseV2 resp{};
  resp.base.status_code = 200;
  resp.base.reason_length = 2;
  resp.base.p_reason = "OK";
  set_known(&resp, 12, "text/plain");  // Content-Type
  TestUnknownHeader unknown_out{7, 3, "X-Reply", "yes"};
  resp.base.headers.unknown_header_count = 1;
  resp.base.headers.p_unknown_headers = &unknown_out;
  TestDataChunk chunk{};
  chunk.data_chunk_type = 0;
  chunk.from_memory.p_buffer = (void*)"hello-httpapi";
  chunk.from_memory.buffer_length = 13;
  resp.base.entity_chunk_count = 1;
  resp.base.p_entity_chunks = &chunk;
  const std::string expected_get =
      "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nX-Reply: yes\r\n"
      "Content-Length: 13\r\n\r\nhello-httpapi";
  CHECK(send(queue, req->base.request_id, 0, &resp, nullptr, &bytes,
             nullptr, 0, nullptr, nullptr) == 0,
        "HttpSendHttpResponse ok");
  CHECK(bytes == expected_get.size(), "bytes sent is the real wire count");
  CHECK(read_exact(client, expected_get),
        "client receives response byte-exact");

  // Keep-alive second request: POST body via COPY_BODY, then a
  // MORE_DATA response completed by HttpSendResponseEntityBody.
  const std::string post_req =
      "POST /app/submit HTTP/1.1\r\nHost: 127.0.0.1\r\n"
      "Content-Type: text/plain\r\nContent-Length: 6\r\n\r\nabc123";
  CHECK(send_all_client(client, post_req), "client sends POST keep-alive");
  CHECK(receive(queue, 0, 1, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0,
        "receive POST with COPY_BODY ok");
  CHECK(req->base.verb == 6, "verb POST parsed");
  CHECK(req->base.connection_id == get_conn_id,
        "keep-alive reuses the connection");
  CHECK(req->base.entity_chunk_count == 1 &&
            req->base.p_entity_chunks[0].from_memory.buffer_length == 6 &&
            memcmp(req->base.p_entity_chunks[0].from_memory.p_buffer,
                   "abc123", 6) == 0,
        "COPY_BODY copied the real entity bytes");
  CHECK((req->base.flags & 1) == 0, "no more entity body after COPY_BODY");
  TestResponseV2 resp2{};
  resp2.base.status_code = 201;
  resp2.base.reason_length = 7;
  resp2.base.p_reason = "Created";
  TestDataChunk chunk2{};
  chunk2.from_memory.p_buffer = (void*)"part1-";
  chunk2.from_memory.buffer_length = 6;
  resp2.base.entity_chunk_count = 1;
  resp2.base.p_entity_chunks = &chunk2;
  CHECK(send(queue, req->base.request_id, 2, &resp2, nullptr, &bytes,
             nullptr, 0, nullptr, nullptr) == 0,
        "send MORE_DATA response ok");
  TestDataChunk chunk3{};
  chunk3.from_memory.p_buffer = (void*)"part2";
  chunk3.from_memory.buffer_length = 5;
  CHECK(send_body(queue, req->base.request_id, 0, 1, &chunk3, &bytes,
                  nullptr, nullptr) == 0,
        "HttpSendResponseEntityBody final ok");
  CHECK(read_exact(client,
                   "HTTP/1.1 201 Created\r\nTransfer-Encoding: chunked\r\n"
                   "\r\n6\r\npart1-\r\n5\r\npart2\r\n0\r\n\r\n"),
        "chunked MORE_DATA response byte-exact");

  // Connection: close semantics + WaitForDisconnect after close.
  CHECK(send_all_client(client,
                        "GET /app/again HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Connection: close\r\n\r\n"),
        "client sends close request");
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0,
        "receive close request ok");
  const u64 close_conn_id = req->base.connection_id;
  TestResponseV2 resp3{};
  resp3.base.status_code = 200;
  resp3.base.reason_length = 2;
  resp3.base.p_reason = "OK";
  TestDataChunk chunk4{};
  chunk4.from_memory.p_buffer = (void*)"bye";
  chunk4.from_memory.buffer_length = 3;
  resp3.base.entity_chunk_count = 1;
  resp3.base.p_entity_chunks = &chunk4;
  CHECK(send(queue, req->base.request_id, 0, &resp3, nullptr, &bytes,
             nullptr, 0, nullptr, nullptr) == 0,
        "send close response ok");
  CHECK(read_exact(client,
                   "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n"
                   "Connection: close\r\n\r\nbye"),
        "close response byte-exact");
  char eof_byte = 0;
  CHECK(recv(client, &eof_byte, 1, 0) == 0,
        "server really closed the connection");
  close(client);
  CHECK(wait(queue, close_conn_id, nullptr) == 0,
        "HttpWaitForDisconnect after close returns success");
  CHECK(wait(queue, 0xDEAD, nullptr) == 87,
        "HttpWaitForDisconnect bogus connection 87");

  // Unmatched prefix gets a real 404 from the stack (pipelined with a
  // matched request the receive then delivers).
  client = connect_client(port);
  CHECK(send_all_client(client,
                        "GET /nope/ HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                        "GET /app/ok HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Connection: close\r\n\r\n"),
        "client pipelines unmatched + matched");
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0 &&
            wide_eq(req->base.cooked_url.p_abs_path,
                    req->base.cooked_url.abs_path_length, "/app/ok"),
        "receive delivers the matched pipelined request");
  resp3.base.entity_chunk_count = 1;
  chunk4.from_memory.p_buffer = (void*)"ok";
  chunk4.from_memory.buffer_length = 2;
  CHECK(send(queue, req->base.request_id, 0, &resp3, nullptr, &bytes,
             nullptr, 0, nullptr, nullptr) == 0,
        "send pipelined response ok");
  CHECK(read_exact(client,
                   "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"
                   "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                   "Connection: close\r\n\r\nok"),
        "unmatched prefix real 404, then matched 200, byte-exact");
  close(client);

  // Entity-body streaming without COPY_BODY, then chunked request.
  client = connect_client(port);
  CHECK(send_all_client(client,
                        "POST /app/stream HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Content-Length: 10\r\n\r\n0123456789"),
        "client sends streaming POST");
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0,
        "receive streaming POST ok");
  CHECK((req->base.flags & 1) != 0 && req->base.entity_chunk_count == 0,
        "MORE_ENTITY_BODY_EXISTS without COPY_BODY");
  char body_buf[16] = {0};
  const u64 stream_id = req->base.request_id;
  CHECK(receive_body(queue, stream_id, 0, body_buf, 4, &bytes, nullptr) ==
                0 &&
            bytes == 4 && memcmp(body_buf, "0123", 4) == 0,
        "entity body first slice");
  CHECK(receive_body(queue, stream_id, 0, body_buf, 4, &bytes, nullptr) ==
                0 &&
            bytes == 4 && memcmp(body_buf, "4567", 4) == 0,
        "entity body second slice");
  CHECK(receive_body(queue, stream_id, 0, body_buf, 4, &bytes, nullptr) ==
                0 &&
            bytes == 2 && memcmp(body_buf, "89", 2) == 0,
        "entity body final slice");
  CHECK(receive_body(queue, stream_id, 0, body_buf, 4, &bytes, nullptr) ==
                38 &&
            bytes == 0,
        "entity body EOF ERROR_HANDLE_EOF");
  resp3.base.entity_chunk_count = 0;
  CHECK(send(queue, stream_id, 0, &resp3, nullptr, &bytes, nullptr, 0,
             nullptr, nullptr) == 0,
        "send streaming response ok");
  CHECK(read_exact(client,
                   "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"),
        "streaming response byte-exact");
  CHECK(send_all_client(client,
                        "POST /app/chunked HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Transfer-Encoding: chunked\r\n"
                        "Connection: close\r\n\r\n"
                        "3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n"),
        "client sends chunked POST");
  CHECK(receive(queue, 0, 1, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0,
        "receive chunked POST COPY_BODY ok");
  CHECK(req->base.entity_chunk_count == 1 &&
            req->base.p_entity_chunks[0].from_memory.buffer_length == 5 &&
            memcmp(req->base.p_entity_chunks[0].from_memory.p_buffer,
                   "abcde", 5) == 0,
        "chunked body decoded from the wire");
  CHECK(send(queue, req->base.request_id, 0, &resp3, nullptr, &bytes,
             nullptr, 0, nullptr, nullptr) == 0,
        "send chunked response ok");
  CHECK(read_exact(client,
                   "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                   "Connection: close\r\n\r\n"),
        "chunked response byte-exact");
  close(client);

  // Too-small receive buffer: ERROR_MORE_DATA + re-receive by ID.
  client = connect_client(port);
  CHECK(send_all_client(client,
                        "GET /app/big HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Connection: close\r\n\r\n"),
        "client sends big-buffer request");
  static char small_buf[64];
  memset(small_buf, 0, sizeof(small_buf));
  bytes = 0;
  CHECK(receive(queue, 0, 0, small_buf, sizeof(small_buf), &bytes,
                nullptr) == 234 &&
            bytes > sizeof(small_buf),
        "small buffer ERROR_MORE_DATA with required size");
  const u64 big_id = ((TestRequestV2*)small_buf)->base.request_id;
  CHECK(big_id != 0, "request ID written on ERROR_MORE_DATA");
  CHECK(receive(queue, big_id, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0 &&
            req->base.request_id == big_id,
        "re-receive by ID with a bigger buffer ok");
  CHECK(send(queue, big_id, 0, &resp3, nullptr, &bytes, nullptr, 0,
             nullptr, nullptr) == 0,
        "send big response ok");
  CHECK(read_exact(client,
                   "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                   "Connection: close\r\n\r\n"),
        "big response byte-exact");
  close(client);

  // Unbound group: real 503 from the stack.
  u64 unbound_group = 0;
  CHECK(create_group(session_id, &unbound_group, 0) == 0,
        "create unbound group ok");
  const auto unbound_url_w =
      wide_of("http://127.0.0.1:" + std::to_string(port) + "/unbound/");
  CHECK(add_url(unbound_group, unbound_url_w.data(), 0, 0) == 0,
        "add unbound URL ok");
  client = connect_client(port);
  CHECK(send_all_client(client,
                        "GET /unbound/x HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                        "GET /app/ok2 HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Connection: close\r\n\r\n"),
        "client pipelines unbound + matched");
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0,
        "receive after unbound 503 ok");
  CHECK(send(queue, req->base.request_id, 0, &resp3, nullptr, &bytes,
             nullptr, 0, nullptr, nullptr) == 0,
        "send after unbound ok");
  CHECK(read_exact(client,
                   "HTTP/1.1 503 Service Unavailable\r\n"
                   "Content-Length: 0\r\n\r\n"
                   "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                   "Connection: close\r\n\r\n"),
        "unbound group real 503 byte-exact");
  close(client);
  CHECK(remove_url(unbound_group, unbound_url_w.data(), 0) == 0,
        "remove unbound URL ok");
  CHECK(close_group(unbound_group) == 0, "close unbound group ok");

  // Properties: timeouts/queue-length round-trip, parked auth,
  // inactive state really 503s.
  struct TimeoutsInfo {
    u32 flags;
    u16 entity_body, drain, request_queue, idle, header_wait, reserved;
    u32 min_send_rate;
  } timeouts{1, 30, 30, 30, 30, 30, 0, 150};
  CHECK(set_session_prop(session_id, 3, &timeouts, sizeof(timeouts)) == 0,
        "set session timeouts ok");
  TimeoutsInfo timeouts_out{};
  CHECK(query_session_prop(session_id, 3, &timeouts_out,
                           sizeof(timeouts_out), &ret_len) == 0 &&
            timeouts_out.flags == 1 && timeouts_out.header_wait == 30 &&
            timeouts_out.entity_body == 30,
        "query session timeouts round-trips");
  u32 queue_length = 5;
  CHECK(set_queue_prop(queue, 4, &queue_length, sizeof(queue_length)) == 0,
        "set queue length ok");
  u32 queue_length_out = 0;
  CHECK(query_queue_prop(queue, 4, &queue_length_out,
                         sizeof(queue_length_out), &ret_len) == 0 &&
            queue_length_out == 5,
        "query queue length round-trips");
  CHECK(set_group_prop(group_id, 0, &timeouts, sizeof(timeouts)) == 50,
        "authentication property parked ERROR_NOT_SUPPORTED");
  CHECK(set_queue_prop(nullptr, 4, &queue_length, sizeof(queue_length)) ==
            6,
        "set queue property bogus handle 6");
  ret_len = 99;
  CHECK(query_group_prop(0xDEAD, 3, &timeouts_out, sizeof(timeouts_out),
                         &ret_len) == 87 &&
            ret_len == 0,
        "query group property bogus 87, length zeroed");
  struct StateInfo {
    u32 flags;
    u32 state;
  } inactive{1, 1}, active{1, 0};
  CHECK(set_group_prop(group_id, 5, &inactive, sizeof(inactive)) == 0,
        "set group inactive ok");
  {
    std::atomic<u32> recv_rc{999};
    std::thread receiver([&] {
      u32 thread_bytes = 0;
      recv_rc = receive(queue, 0, 0, request_buf, sizeof(request_buf),
                        &thread_bytes, nullptr);
    });
    client = connect_client(port);
    CHECK(send_all_client(client,
                          "GET /app/inactive HTTP/1.1\r\n"
                          "Host: 127.0.0.1\r\n\r\n"),
          "client sends to inactive group");
    CHECK(read_exact(client,
                     "HTTP/1.1 503 Service Unavailable\r\n"
                     "Content-Length: 0\r\n\r\n"),
          "inactive group real 503 byte-exact");
    CHECK(set_group_prop(group_id, 5, &active, sizeof(active)) == 0,
          "set group active again ok");
    CHECK(send_all_client(client,
                          "GET /app/back HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                          "Connection: close\r\n\r\n"),
          "client sends after reactivation");
    receiver.join();
    CHECK(recv_rc == 0, "blocked receive delivered after reactivation");
    CHECK(send(queue, req->base.request_id, 0, &resp3, nullptr, &bytes,
               nullptr, 0, nullptr, nullptr) == 0,
          "send reactivated response ok");
    CHECK(read_exact(client,
                     "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                     "Connection: close\r\n\r\n"),
          "reactivated response byte-exact");
    close(client);
  }

  // Overlapped (async) is parked named, never fake-completed.
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                (void*)(uintptr_t)1) == 50,
        "overlapped receive parked ERROR_NOT_SUPPORTED");
  CHECK(send(queue, 123, 0, &resp3, nullptr, &bytes, nullptr, 0,
             (void*)(uintptr_t)1, nullptr) == 50,
        "overlapped send parked ERROR_NOT_SUPPORTED");
  CHECK(send(queue, 123, 0, &resp3, nullptr, &bytes, nullptr, 0, nullptr,
             nullptr) == 87,
        "send unknown request ID 87");
  CHECK(receive(nullptr, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 6,
        "receive bogus queue ERROR_INVALID_HANDLE");
  CHECK(cancel(nullptr, 0, nullptr) == 6,
        "HttpCancelHttpRequest bogus queue 6");
  CHECK(wait(nullptr, 0, nullptr) == 6,
        "HttpWaitForDisconnect bogus queue 6");

  // Cancel a delivered request: connection really drops.
  client = connect_client(port);
  CHECK(send_all_client(client,
                        "GET /app/cancelme HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "\r\n"),
        "client sends cancel request");
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0,
        "receive cancel request ok");
  CHECK(cancel(queue, req->base.request_id, nullptr) == 0,
        "HttpCancelHttpRequest ok");
  CHECK(send(queue, req->base.request_id, 0, &resp3, nullptr, &bytes,
             nullptr, 0, nullptr, nullptr) == 87,
        "send after cancel 87");
  CHECK(recv(client, &eof_byte, 1, 0) == 0,
        "cancel really closed the connection");
  close(client);

  // v1 surface: HttpCreateHttpHandle + HttpAddUrl/HttpRemoveUrl.
  void* queue_v1 = nullptr;
  CHECK(create_handle(&queue_v1, 0) == 0 && queue_v1 != nullptr,
        "HttpCreateHttpHandle ok");
  const auto v1_url_w =
      wide_of("http://127.0.0.1:" + std::to_string(port) + "/v1/");
  CHECK(add_url_v1(queue_v1, v1_url_w.data(), nullptr) == 0,
        "HttpAddUrl v1 ok");
  client = connect_client(port);
  CHECK(send_all_client(client,
                        "GET /v1/x HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Connection: close\r\n\r\n"),
        "client sends v1 request");
  CHECK(receive(queue_v1, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 0 &&
            req->base.verb == 4,
        "receive on v1 queue ok");
  CHECK(send(queue_v1, req->base.request_id, 0, &resp3, nullptr, &bytes,
             nullptr, 0, nullptr, nullptr) == 0,
        "send on v1 queue ok");
  CHECK(read_exact(client,
                   "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                   "Connection: close\r\n\r\n"),
        "v1 response byte-exact");
  close(client);
  CHECK(remove_url_v1(queue_v1, v1_url_w.data()) == 0,
        "HttpRemoveUrl v1 ok");
  CHECK(close_queue(queue_v1) == 0, "close v1 queue ok");
  CHECK(close_queue(queue_v1) == 6, "double close queue 6");

  // Shutdown wakes a blocked receiver with ERROR_OPERATION_ABORTED.
  {
    std::atomic<u32> recv_rc{999};
    std::thread receiver([&] {
      u32 thread_bytes = 0;
      recv_rc = receive(queue, 0, 0, request_buf, sizeof(request_buf),
                        &thread_bytes, nullptr);
    });
    // Give the receiver a moment to block inside the call.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(shutdown_queue(queue) == 0, "HttpShutdownRequestQueue ok");
    receiver.join();
    CHECK(recv_rc == 995,
          "blocked receive wakes ERROR_OPERATION_ABORTED on shutdown");
  }
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 995,
        "receive on shut-down queue ERROR_OPERATION_ABORTED");
  CHECK(close_queue(queue) == 0, "close queue ok");
  CHECK(receive(queue, 0, 0, request_buf, sizeof(request_buf), &bytes,
                nullptr) == 6,
        "receive on closed queue ERROR_INVALID_HANDLE");

  // Shutdown cleanliness: removing the URL + closing everything
  // releases the listening port for real.
  CHECK(remove_url(group_id, app_url_w.data(), 0) == 0,
        "remove app URL ok");
  CHECK(close_group(group_id) == 0, "close group ok");
  CHECK(close_session(session_id) == 0, "close session ok");
  {
    // A fresh connect must be refused: the listener is really gone
    // (TIME_WAIT sockets from closed connections do not accept).
    const int probe = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in probe_addr{};
    probe_addr.sin_family = AF_INET;
    probe_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    probe_addr.sin_port = htons((u16)port);
    const int probe_rc =
        connect(probe, (sockaddr*)&probe_addr, sizeof(probe_addr));
    if (probe_rc == 0)
      printf("port-release probe unexpectedly connected"), putchar(10);
    CHECK(probe_rc != 0, "listening port released after remove/close");
    close(probe);
  }
  CHECK(http_term(1, nullptr) == 0, "HttpTerminate final ok");
  CHECK(http_term(1, nullptr) == 87, "HttpTerminate past zero again 87");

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
