// tiramisu/src/trt/bridge_httpapi.cpp
// HTTP Server API (httpapi.dll) depth: a real HTTP/1.1 server.
//
// What is real here (bytes on a real socket, parsed and written by
// this code; nothing is simulated):
//   * HttpInitialize/HttpTerminate refcounts; terminating the last
//     SERVER reference tears down every listener/connection/queue.
//   * Server sessions, URL groups, request queues (v1 handle and v2
//     named/unnamed, OPEN_EXISTING), binding a group to a queue.
//   * HttpAddUrlToUrlGroup/HttpAddUrl really bind+listen on the URL's
//     address/port. Port already in use fails ERROR_ALREADY_EXISTS
//     with a named log line; a duplicate URL prefix likewise. A
//     listening socket therefore always really listens.
//   * URL prefix routing: longest prefix wins, specific host beats
//     "+" (strong wildcard) beats "*" (weak wildcard). No match gets
//     a real 404 from this stack; a match whose group is unbound, shut
//     down, inactive or over its queue length gets a real 503. That
//     mirrors http.sys, which answers those itself.
//   * HttpReceiveHttpRequest blocks, accepts, parses the request line
//     and headers from the wire, and fills HTTP_REQUEST_V1/V2 (verb,
//     raw/cooked URL, known+unknown headers, transport addresses,
//     bytes received, UrlContext). COPY_BODY copies entity bytes into
//     the caller's buffer; otherwise HttpReceiveRequestEntityBody
//     streams Content-Length or chunked bodies (100-continue sent
//     when the client asked and the app starts reading the body).
//     A too-small buffer returns ERROR_MORE_DATA with the required
//     size and the request ID, and the request can be re-received.
//   * HttpSendHttpResponse writes status line, known+unknown headers
//     and FromMemory entity chunks exactly as given (auto
//     Content-Length, or chunked framing under MORE_DATA when the app
//     set neither); HttpSendResponseEntityBody appends more, with
//     trailers on the final chunk. Keep-alive follows HTTP/1.0/1.1
//     and Connection rules; DISCONNECT and unread request bodies
//     close the connection, and say so in the response.
//   * HttpWaitForDisconnect really waits for the peer to go away.
//     HttpCancelHttpRequest drops a pending/delivered request.
//     HttpShutdownRequestQueue wakes blocked receivers with
//     ERROR_OPERATION_ABORTED and 503s new arrivals.
//   * Properties: binding, timeouts (header-wait/entity-body/idle/
//     request-queue are enforced), state (inactive -> 503), queue
//     length (enforced), 503 verbosity. Query returns the values in
//     force.
//
// Parked named (ERROR_NOT_SUPPORTED + one plain-words log line, never
// fake success): https URLs / SSL client certs, HTTP/2, server
// authentication, async overlapped I/O (synchronous calls only),
// controller/delegation queues, fragment-cache and file-handle entity
// chunks, IPv6 URL hosts, logging/QoS/channel-bind/protection-level/
// listen-endpoint properties, and the pointer-carrying request/
// response structures for 32-bit (PE32) guests, whose inner pointers
// are guest VAs this bridge cannot translate yet (session/group/
// queue/URL management still works for PE32; receive/send name the
// limit instead of writing through a wrong layout).
//
// Wine reference (structure only): dlls/httpapi/httpapi_main.c and
// include/http.h (pinned Wine commit in net_http.h). The transport
// uses the host socket API directly (Winsock on the console host,
// POSIX in the Linux test harness), like net_http.cpp.
#include "bridge_httpapi.h"

#include "images.h"
#include "thunk.h"
#include "trt.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  pragma comment(lib, "ws2_32.lib")
typedef SOCKET sock_t;
#  define HTTP_INVALID_SOCK INVALID_SOCKET
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <sys/select.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <unistd.h>
typedef int sock_t;
#  define HTTP_INVALID_SOCK (-1)
#endif

namespace {

// ---- Win32 error codes (documented values) ----
constexpr u32 k_success = 0;
constexpr u32 k_file_not_found = 2;
constexpr u32 k_invalid_handle = 6;
constexpr u32 k_not_enough_memory = 8;
constexpr u32 k_handle_eof = 38;
constexpr u32 k_not_supported = 50;
constexpr u32 k_invalid_parameter = 87;
constexpr u32 k_insufficient_buffer = 122;
constexpr u32 k_already_exists = 183;
constexpr u32 k_more_data = 234;
constexpr u32 k_operation_aborted = 995;

// Log each (entry point, verdict) once: polling titles would otherwise
// flood the log with the same named failure every frame.
std::mutex g_logged_mu;
std::vector<std::string> g_logged;

void log_once(const char* what, const char* verdict) {
  const std::string key = std::string(what) + "!" + verdict;
  bool first = false;
  {
    std::lock_guard<std::mutex> lk(g_logged_mu);
    first = std::find(g_logged.begin(), g_logged.end(), key) == g_logged.end();
    if (first) g_logged.push_back(key);
  }
  if (first) {
    char line[384];
    snprintf(line, sizeof(line), "trt: httpapi %s -> %s", what, verdict);
    trt_core_log(line);
  }
}
u32 http_fail(const char* what, u32 error, const char* verdict) {
  log_once(what, verdict);
  return error;
}
u32 not_supported(const char* what, const char* why) {
  char verdict[256];
  snprintf(verdict, sizeof(verdict), "ERROR_NOT_SUPPORTED (%s)", why);
  return http_fail(what, k_not_supported, verdict);
}
u32 invalid_param(const char* what, const char* why) {
  char verdict[256];
  snprintf(verdict, sizeof(verdict), "ERROR_INVALID_PARAMETER (%s)", why);
  return http_fail(what, k_invalid_parameter, verdict);
}

// ---- guest structures (x64 layout, http.h) ----
struct GuestKnownHeader {
  u16 raw_value_length;
  const char* p_raw_value;
};
struct GuestUnknownHeader {
  u16 name_length;
  u16 raw_value_length;
  const char* p_name;
  const char* p_raw_value;
};
struct GuestCookedUrl {
  u16 full_url_length;
  u16 host_length;
  u16 abs_path_length;
  u16 query_string_length;
  const u16* p_full_url;
  const u16* p_host;
  const u16* p_abs_path;
  const u16* p_query_string;
};
struct GuestTransportAddress {
  void* p_remote_address;
  void* p_local_address;
};
struct GuestRequestHeaders {
  u16 unknown_header_count;
  GuestUnknownHeader* p_unknown_headers;
  u16 trailer_count;
  GuestUnknownHeader* p_trailers;
  GuestKnownHeader known_headers[41];  // HttpHeaderRequestMaximum
};
struct GuestResponseHeaders {
  u16 unknown_header_count;
  GuestUnknownHeader* p_unknown_headers;
  u16 trailer_count;
  GuestUnknownHeader* p_trailers;
  GuestKnownHeader known_headers[30];  // HttpHeaderResponseMaximum
};
struct GuestDataChunk {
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
    struct {
      u16 fragment_name_length;
      const u16* p_fragment_name;
    } from_fragment_cache;
  };
};
struct GuestRequestV1 {
  u32 flags;
  u64 connection_id;
  u64 request_id;
  u64 url_context;
  u16 version_major;
  u16 version_minor;
  i32 verb;
  u16 unknown_verb_length;
  u16 raw_url_length;
  const char* p_unknown_verb;
  const char* p_raw_url;
  GuestCookedUrl cooked_url;
  GuestTransportAddress address;
  GuestRequestHeaders headers;
  u64 bytes_received;
  u16 entity_chunk_count;
  GuestDataChunk* p_entity_chunks;
  u64 raw_connection_id;
  void* p_ssl_info;
};
struct GuestRequestV2 {
  GuestRequestV1 base;
  u16 request_info_count;
  void* p_request_info;
};
struct GuestResponseV1 {
  u32 flags;
  u16 version_major;
  u16 version_minor;
  u16 status_code;
  u16 reason_length;
  const char* p_reason;
  GuestResponseHeaders headers;
  u16 entity_chunk_count;
  GuestDataChunk* p_entity_chunks;
};
struct GuestResponseV2 {
  GuestResponseV1 base;
  u16 response_info_count;
  void* p_response_info;
};
static_assert(sizeof(GuestKnownHeader) == 16, "HTTP_KNOWN_HEADER x64");
static_assert(sizeof(GuestUnknownHeader) == 24, "HTTP_UNKNOWN_HEADER x64");
static_assert(sizeof(GuestCookedUrl) == 40, "HTTP_COOKED_URL x64");
static_assert(sizeof(GuestRequestHeaders) == 688, "HTTP_REQUEST_HEADERS x64");
static_assert(sizeof(GuestResponseHeaders) == 512, "HTTP_RESPONSE_HEADERS x64");
static_assert(sizeof(GuestDataChunk) == 32, "HTTP_DATA_CHUNK x64");
static_assert(offsetof(GuestRequestV1, connection_id) == 8, "request layout");
static_assert(offsetof(GuestRequestV1, cooked_url) == 64, "request layout");
static_assert(offsetof(GuestRequestV1, headers) == 120, "request layout");
static_assert(offsetof(GuestRequestV1, bytes_received) == 808, "request layout");
static_assert(sizeof(GuestRequestV1) == 848, "HTTP_REQUEST_V1 x64");
static_assert(sizeof(GuestRequestV2) == 864, "HTTP_REQUEST_V2 x64");
static_assert(offsetof(GuestResponseV1, headers) == 24, "response layout");
static_assert(sizeof(GuestResponseV1) == 552, "HTTP_RESPONSE_V1 x64");
static_assert(sizeof(GuestResponseV2) == 568, "HTTP_RESPONSE_V2 x64");

// Known-header names by HTTP_HEADER_ID. Request and response arrays
// share ids 0..19 and diverge after that (http.h).
const char* const k_general_entity_headers[20] = {
    "Cache-Control",   "Connection",    "Date",           "Keep-Alive",
    "Pragma",          "Trailer",       "Transfer-Encoding", "Upgrade",
    "Via",             "Warning",       "Allow",          "Content-Length",
    "Content-Type",    "Content-Encoding", "Content-Language",
    "Content-Location", "Content-MD5",  "Content-Range",  "Expires",
    "Last-Modified",
};
const char* const k_request_headers[21] = {
    "Accept", "Accept-Charset", "Accept-Encoding", "Accept-Language",
    "Authorization", "Cookie", "Expect", "From", "Host", "If-Match",
    "If-Modified-Since", "If-None-Match", "If-Range",
    "If-Unmodified-Since", "Max-Forwards", "Proxy-Authorization",
    "Referer", "Range", "TE", "Translate", "User-Agent",
};
const char* const k_response_headers[10] = {
    "Accept-Ranges", "Age", "ETag", "Location", "Proxy-Authenticate",
    "Retry-After", "Server", "Set-Cookie", "Vary", "WWW-Authenticate",
};
constexpr int k_req_header_count = 41;
constexpr int k_resp_header_count = 30;

const char* known_header_name(bool request, int id) {
  if (id < 0) return nullptr;
  if (id < 20) return k_general_entity_headers[id];
  if (request)
    return id < k_req_header_count ? k_request_headers[id - 20] : nullptr;
  return id < k_resp_header_count ? k_response_headers[id - 20] : nullptr;
}

std::string lower_of(const std::string& s) {
  std::string out = s;
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}
bool iequals(const std::string& a, const std::string& b) {
  return lower_of(a) == lower_of(b);
}
int known_header_id(bool request, const std::string& name) {
  const int count = request ? k_req_header_count : k_resp_header_count;
  for (int i = 0; i < count; ++i)
    if (iequals(name, known_header_name(request, i))) return i;
  return -1;
}

// HTTP_VERB values (http.h).
int verb_id(const std::string& method) {
  static const char* const k_verbs[] = {
      "OPTIONS", "GET",   "HEAD",    "POST",   "PUT",     "DELETE",
      "TRACE",   "CONNECT", "TRACK", "MOVE",   "COPY",    "PROPFIND",
      "PROPPATCH", "MKCOL", "LOCK",  "UNLOCK", "SEARCH",
  };
  for (int i = 0; i < 17; ++i)
    if (method == k_verbs[i]) return i + 3;  // Unparsed/Unknown/Invalid first
  return 1;                                  // HttpVerbUnknown
}

// ---- socket helpers ----
bool sock_init_once() {
#ifdef _WIN32
  static std::atomic<int> done{0};
  if (!done.load()) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    done.store(1);
  }
#endif
  return true;
}
void sock_close(sock_t s) {
  if (s == HTTP_INVALID_SOCK) return;
#ifdef _WIN32
  closesocket(s);
#else
  close(s);
#endif
}
void sock_shutdown(sock_t s) {
  if (s == HTTP_INVALID_SOCK) return;
#ifdef _WIN32
  shutdown(s, SD_BOTH);
#else
  shutdown(s, SHUT_RDWR);
#endif
}
// Wait until readable (want_read) or writable; 1 ready, 0 timeout, -1 error.
int sock_wait(sock_t s, bool want_read, int timeout_ms) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  timeval tv;
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
#ifdef _WIN32
  const int r = select(0, want_read ? &set : nullptr,
                       want_read ? nullptr : &set, nullptr, &tv);
#else
  const int r = select(static_cast<int>(s) + 1, want_read ? &set : nullptr,
                       want_read ? nullptr : &set, nullptr, &tv);
#endif
  if (r > 0) return 1;
  if (r == 0) return 0;
  return -1;
}
int sock_last_error() {
#ifdef _WIN32
  return WSAGetLastError();
#else
  return errno;
#endif
}
bool sock_addr_in_use() {
#ifdef _WIN32
  return WSAGetLastError() == WSAEADDRINUSE;
#else
  return errno == EADDRINUSE;
#endif
}

// ---- server state ----
struct Timeouts {
  u16 entity_body = 120;
  u16 drain_entity_body = 120;
  u16 request_queue = 120;
  u16 idle_connection = 120;
  u16 header_wait = 120;
  u32 min_send_rate = 150;
};
struct Props {
  Timeouts timeouts;
  bool timeouts_set = false;
  u32 state = 0;  // 0 active, 1 inactive
  bool state_set = false;
  u32 queue_length = 1000;
  bool queue_length_set = false;
  u32 verbosity = 1;  // Http503ResponseVerbosityLimited
  bool verbosity_set = false;
};
struct Queue {
  u64 handle = 0;
  int version = 2;
  std::string name;
  bool shutdown = false;
  bool closed = false;
  Props props;
};
struct Session {
  u64 id = 0;
  bool closed = false;
  Props props;
};
struct Group {
  u64 id = 0;
  u64 session_id = 0;
  u64 queue_handle = 0;  // 0 = unbound
  bool closed = false;
  Props props;
};
struct Listener {
  sock_t fd = HTTP_INVALID_SOCK;
  u32 bind_ip = 0;  // network byte order
  u16 port = 0;
  int refs = 0;   // registrations using it
  int users = 0;  // receive loops currently selecting on it
  bool dead = false;
};
struct Registration {
  u64 reg_id = 0;
  std::string host;    // lower-case: "+", "*", hostname or IPv4 literal
  u16 port = 80;
  std::string prefix;  // decoded path prefix, starts and ends with '/'
  u64 group_id = 0;    // v2 registration
  u64 queue_handle = 0;  // v1 direct registration
  u64 context = 0;
  std::shared_ptr<Listener> listener;
};
struct Conn {
  u64 id = 0;
  sock_t fd = HTTP_INVALID_SOCK;
  sockaddr_in remote{};
  sockaddr_in local{};
  std::string buf;  // bytes read from the wire, not yet consumed
  bool claimed = false;  // a receive loop or an outstanding request owns it
  bool closed = false;
  std::chrono::steady_clock::time_point last_activity =
      std::chrono::steady_clock::now();
  std::mutex mu;  // guards fd close vs. peek/send/recv syscalls
};
struct ParsedHead {
  std::string method;
  std::string target;       // as sent (pRawUrl)
  std::string path;         // decoded, no query
  std::string query;        // including '?', or empty
  int version_major = 1;
  int version_minor = 1;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string host;         // Host header without port, may be empty
  long long content_length = -1;
  bool chunked = false;
  bool expect_continue = false;
  bool keep_alive = true;
  size_t head_bytes = 0;
};
struct Request {
  u64 id = 0;
  u64 conn_id = 0;
  u64 queue_handle = 0;
  u64 group_id = 0;
  u64 context = 0;
  ParsedHead head;
  bool delivered = false;
  bool cancelled = false;
  bool response_started = false;
  bool response_final = false;
  bool chunked_response = false;
  long long response_cl_remaining = -1;
  std::vector<std::pair<std::string, std::string>> trailers;
  // request-body stream state
  long long body_cl_remaining = 0;
  bool body_chunked = false;
  u64 chunk_remaining = 0;
  bool chunk_size_pending = true;
  bool body_eof = false;
  bool continue_sent = false;
  std::chrono::steady_clock::time_point queued_at =
      std::chrono::steady_clock::now();
};

struct HttpState {
  std::mutex mu;
  int init_server = 0;
  int init_config = 0;
  u64 next_seq = 1;
  std::map<u64, std::shared_ptr<Queue>> queues;
  std::map<std::string, u64> queue_names;
  std::map<u64, std::shared_ptr<Session>> sessions;
  std::map<u64, std::shared_ptr<Group>> groups;
  std::vector<std::shared_ptr<Registration>> registrations;
  std::map<u64, std::shared_ptr<Conn>> conns;
  std::map<u64, std::shared_ptr<Request>> requests;
  std::vector<u64> closed_conn_ids;  // for WaitForDisconnect after close
};
HttpState& state() {
  static HttpState s;
  return s;
}
// Small integer handles/IDs (tag in the low byte) so they round-trip
// through a 32-bit guest register untouched.
u64 mint_id(HttpState& s, u64 tag) { return (s.next_seq++ << 8) | tag; }
constexpr u64 k_tag_queue = 0x51;
constexpr u64 k_tag_session = 0x53;
constexpr u64 k_tag_group = 0x47;
constexpr u64 k_tag_request = 0x52;
constexpr u64 k_tag_conn = 0x43;
constexpr u64 k_tag_reg = 0x55;

bool guest_is_pe32() {
  const trt_image* img = trt_images_first();
  return img && img->is_pe32;
}

// UTF-16 guest string -> UTF-8 (bounded). False on null/overlong.
bool wide_to_utf8(const u16* in, std::string* out) {
  if (!in) return false;
  out->clear();
  for (size_t i = 0; i < 8192; ++i) {
    u32 cp = in[i];
    if (cp == 0) return true;
    if (cp >= 0xD800 && cp <= 0xDBFF && in[i + 1] >= 0xDC00 &&
        in[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (in[i + 1] - 0xDC00);
      ++i;
    }
    if (cp < 0x80) {
      out->push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return false;
}
std::vector<u16> utf8_to_wide(const std::string& in) {
  std::vector<u16> out;
  size_t i = 0;
  while (i < in.size()) {
    const unsigned char c = static_cast<unsigned char>(in[i]);
    u32 cp = 0;
    size_t len = 1;
    if (c < 0x80) {
      cp = c;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < in.size()) {
      cp = ((c & 0x1F) << 6) |
           (static_cast<unsigned char>(in[i + 1]) & 0x3F);
      len = 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < in.size()) {
      cp = ((c & 0x0F) << 12) |
           ((static_cast<unsigned char>(in[i + 1]) & 0x3F) << 6) |
           (static_cast<unsigned char>(in[i + 2]) & 0x3F);
      len = 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < in.size()) {
      cp = ((c & 0x07) << 18) |
           ((static_cast<unsigned char>(in[i + 1]) & 0x3F) << 12) |
           ((static_cast<unsigned char>(in[i + 2]) & 0x3F) << 6) |
           (static_cast<unsigned char>(in[i + 3]) & 0x3F);
      len = 4;
    } else {
      cp = 0xFFFD;
    }
    i += len;
    if (cp < 0x10000) {
      out.push_back(static_cast<u16>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<u16>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<u16>(0xDC00 + (cp & 0x3FF)));
    }
  }
  return out;
}

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
std::string percent_decode(const std::string& in) {
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size() && hex_digit(in[i + 1]) >= 0 &&
        hex_digit(in[i + 2]) >= 0) {
      out.push_back(
          static_cast<char>(hex_digit(in[i + 1]) * 16 + hex_digit(in[i + 2])));
      i += 2;
    } else {
      out.push_back(in[i]);
    }
  }
  return out;
}
bool parse_ipv4(const std::string& s, u32* out_network_order) {
  in_addr addr;
  if (inet_pton(AF_INET, s.c_str(), &addr) != 1) return false;
  *out_network_order = addr.s_addr;
  return true;
}
std::string ipv4_text(u32 network_order) {
  in_addr addr;
  addr.s_addr = network_order;
  char buf[INET_ADDRSTRLEN] = {0};
  if (!inet_ntop(AF_INET, &addr, buf, sizeof(buf))) return "0.0.0.0";
  return buf;
}

// Parse a registration URL: http://host[:port]/prefix/
// Returns k_success or an error code; *why names the failure.
u32 parse_registration_url(const std::string& url, std::string* host,
                           u16* port, std::string* prefix, const char** why) {
  const size_t scheme_end = url.find("://");
  if (scheme_end == std::string::npos) {
    *why = "URL must be http://host[:port]/prefix/";
    return k_invalid_parameter;
  }
  const std::string scheme = lower_of(url.substr(0, scheme_end));
  if (scheme == "https") {
    *why = "https URL (SSL is parked; no TLS server here)";
    return k_not_supported;
  }
  if (scheme != "http") {
    *why = "only http:// URL prefixes can be registered";
    return k_invalid_parameter;
  }
  const std::string rest = url.substr(scheme_end + 3);
  const size_t slash = rest.find('/');
  const std::string authority =
      slash == std::string::npos ? rest : rest.substr(0, slash);
  std::string path =
      slash == std::string::npos ? "/" : rest.substr(slash);
  if (authority.empty() || authority.find('@') != std::string::npos) {
    *why = "URL host missing or userinfo present";
    return k_invalid_parameter;
  }
  if (path.find('?') != std::string::npos ||
      path.find('#') != std::string::npos) {
    *why = "URL prefix must not contain a query or fragment";
    return k_invalid_parameter;
  }
  std::string host_part = authority;
  long port_value = 80;
  if (!authority.empty() && authority[0] == '[') {
    *why = "IPv6 URL host (parked; IPv4/hostname/wildcard only)";
    return k_not_supported;
  }
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    host_part = authority.substr(0, colon);
    const std::string port_text = authority.substr(colon + 1);
    if (port_text.empty()) {
      *why = "URL port missing after ':'";
      return k_invalid_parameter;
    }
    port_value = 0;
    for (char c : port_text) {
      if (c < '0' || c > '9') {
        *why = "URL port is not numeric";
        return k_invalid_parameter;
      }
      port_value = port_value * 10 + (c - '0');
      if (port_value > 65535) {
        *why = "URL port out of range";
        return k_invalid_parameter;
      }
    }
  }
  if (host_part.empty()) {
    *why = "URL host missing";
    return k_invalid_parameter;
  }
  if (port_value == 0) {
    *why = "URL port must not be 0";
    return k_invalid_parameter;
  }
  *host = lower_of(host_part);
  *port = static_cast<u16>(port_value);
  path = percent_decode(path);
  if (path.empty() || path[0] != '/') path = "/" + path;
  if (path.back() != '/') path += '/';
  *prefix = path;
  return k_success;
}

// Address a registration host binds: wildcard/hostname bind all
// interfaces (the host part is then Host-header matching, as in
// http.sys); an IPv4 literal binds that address; localhost binds
// loopback. False when a hostname cannot be resolved at all.
bool bind_address_for_host(const std::string& host, u32* out) {
  if (host == "+" || host == "*") {
    *out = INADDR_ANY;
    return true;
  }
  if (host == "localhost") {
    return parse_ipv4("127.0.0.1", out);
  }
  if (parse_ipv4(host, out)) return true;
  // Hostname: it must at least resolve, then bind any (Host matching
  // does the discrimination, like http.sys without an IP listen list).
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res)
    return false;
  freeaddrinfo(res);
  *out = INADDR_ANY;
  return true;
}

// Acquire (creating if needed) the listener for bind_ip:port.
// Caller holds state().mu. On failure returns an error code.
u32 acquire_listener(u32 bind_ip, u16 port, std::shared_ptr<Listener>* out) {
  HttpState& s = state();
  for (const auto& reg : s.registrations) {
    if (reg->listener && !reg->listener->dead &&
        (reg->listener->bind_ip == bind_ip ||
         reg->listener->bind_ip == INADDR_ANY) &&
        reg->listener->port == port) {
      reg->listener->refs++;
      *out = reg->listener;
      return k_success;
    }
  }
  if (!sock_init_once()) return k_not_enough_memory;
  const sock_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd == HTTP_INVALID_SOCK) return k_not_enough_memory;
  // No SO_REUSEADDR: a port another process is listening on must fail
  // named, not silently share. (TIME_WAIT-only reuse is the cost.)
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = bind_ip;
  addr.sin_port = htons(port);
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    const bool in_use = sock_addr_in_use();
    const int err = sock_last_error();
    sock_close(fd);
    if (in_use) {
      char line[256];
      snprintf(line, sizeof(line),
               "trt: httpapi listen %s:%u -> ERROR_ALREADY_EXISTS "
               "(port already in use; not listening)",
               ipv4_text(bind_ip).c_str(), port);
      trt_core_log(line);
      return k_already_exists;
    }
    char line[256];
    snprintf(line, sizeof(line),
             "trt: httpapi listen %s:%u -> bind failed (host error %d)",
             ipv4_text(bind_ip).c_str(), port, err);
    trt_core_log(line);
    return k_invalid_parameter;
  }
  if (listen(fd, 128) != 0) {
    sock_close(fd);
    return k_invalid_parameter;
  }
  auto listener = std::make_shared<Listener>();
  listener->fd = fd;
  listener->bind_ip = bind_ip;
  listener->port = port;
  listener->refs = 1;
  *out = listener;
  return k_success;
}
// Caller holds state().mu.
void release_listener(const std::shared_ptr<Listener>& listener) {
  if (!listener) return;
  if (--listener->refs > 0) return;
  listener->dead = true;
  if (listener->users == 0 && listener->fd != HTTP_INVALID_SOCK) {
    sock_close(listener->fd);
    listener->fd = HTTP_INVALID_SOCK;
  }
}
// Caller holds state().mu.
void remove_registration_locked(std::shared_ptr<Registration> reg) {
  HttpState& s = state();
  s.registrations.erase(
      std::remove(s.registrations.begin(), s.registrations.end(), reg),
      s.registrations.end());
  release_listener(reg->listener);
  reg->listener.reset();
}

// Close a connection for real. Caller holds state().mu (or the conn is
// already out of the map).
void close_conn_locked(std::shared_ptr<Conn> conn) {
  HttpState& s = state();
  {
    std::lock_guard<std::mutex> lk(conn->mu);
    if (conn->fd != HTTP_INVALID_SOCK) {
      sock_shutdown(conn->fd);
      sock_close(conn->fd);
      conn->fd = HTTP_INVALID_SOCK;
    }
    conn->closed = true;
  }
  if (s.conns.erase(conn->id)) {
    s.closed_conn_ids.push_back(conn->id);
    if (s.closed_conn_ids.size() > 4096)
      s.closed_conn_ids.erase(s.closed_conn_ids.begin(),
                              s.closed_conn_ids.begin() + 1024);
  }
}

// Send all bytes, in slices so cancellation/shutdown stays responsive.
// Returns bytes actually sent; *complete says whether all went out.
u64 conn_send_all(const std::shared_ptr<Conn>& conn, const char* data,
                  size_t len, const std::shared_ptr<Request>& req,
                  bool* complete) {
  size_t sent = 0;
  *complete = false;
  while (sent < len) {
    if (req && req->cancelled) return sent;
    sock_t fd;
    {
      std::lock_guard<std::mutex> lk(conn->mu);
      fd = conn->fd;
    }
    if (fd == HTTP_INVALID_SOCK) return sent;
    if (sock_wait(fd, false, 100) <= 0) {
      // Writable wait timed out or errored: check the fd is still ours.
      std::lock_guard<std::mutex> lk(conn->mu);
      if (conn->fd != fd || conn->closed) return sent;
      continue;
    }
    int n;
    {
      std::lock_guard<std::mutex> lk(conn->mu);
      if (conn->fd != fd) return sent;
      n = static_cast<int>(
          send(fd, data + sent, static_cast<int>(len - sent), 0));
    }
    if (n <= 0) return sent;
    sent += static_cast<size_t>(n);
    conn->last_activity = std::chrono::steady_clock::now();
  }
  *complete = true;
  return sent;
}
u64 conn_send_all(const std::shared_ptr<Conn>& conn, const std::string& data,
                  const std::shared_ptr<Request>& req, bool* complete) {
  return conn_send_all(conn, data.data(), data.size(), req, complete);
}

// Effective properties for a request routed via group/queue: queue
// wins over group wins over session wins over defaults.
Props effective_props(const std::shared_ptr<Queue>& queue,
                      const std::shared_ptr<Group>& group,
                      const std::shared_ptr<Session>& session) {
  Props out;
  const Props* layers[3] = {session ? &session->props : nullptr,
                            group ? &group->props : nullptr,
                            queue ? &queue->props : nullptr};
  for (const Props* p : layers) {
    if (!p) continue;
    if (p->timeouts_set) out.timeouts = p->timeouts;
    if (p->state_set) out.state = p->state;
    if (p->queue_length_set) out.queue_length = p->queue_length;
    if (p->verbosity_set) out.verbosity = p->verbosity;
  }
  out.timeouts_set = out.state_set = out.queue_length_set =
      out.verbosity_set = true;
  return out;
}
int timeout_seconds(u16 value, int fallback) {
  return value == 0 ? fallback : value;
}

struct Route {
  std::shared_ptr<Registration> reg;
  std::shared_ptr<Group> group;
  std::shared_ptr<Session> session;
  std::shared_ptr<Queue> queue;  // may be null (unbound group)
};
// Caller holds state().mu. Longest prefix, then specific host over
// "+" over "*", then earliest registration.
bool route_request(const ParsedHead& head, u16 local_port, Route* out) {
  HttpState& s = state();
  int best_score = -1;
  size_t best_prefix = 0;
  for (const auto& reg : s.registrations) {
    if (reg->port != local_port) continue;
    const std::string& prefix = reg->prefix;
    // http.sys URL-prefix matching is case-insensitive.
    const std::string path_lower = lower_of(head.path);
    const std::string prefix_lower = lower_of(prefix);
    const bool path_match =
        path_lower == prefix_lower.substr(0, prefix_lower.size() - 1) ||
        path_lower.compare(0, prefix_lower.size(), prefix_lower) == 0;
    if (!path_match) continue;
    int host_score;
    if (reg->host == "*") {
      host_score = 0;
    } else if (reg->host == "+") {
      host_score = 1;
    } else if (!head.host.empty() && iequals(head.host, reg->host)) {
      host_score = 2;
    } else {
      continue;
    }
    if (prefix.size() > best_prefix ||
        (prefix.size() == best_prefix && host_score > best_score)) {
      best_prefix = prefix.size();
      best_score = host_score;
      out->reg = reg;
    }
  }
  if (!out->reg) return false;
  if (out->reg->group_id) {
    auto git = s.groups.find(out->reg->group_id);
    if (git != s.groups.end() && !git->second->closed) {
      out->group = git->second;
      auto sit = s.sessions.find(out->group->session_id);
      if (sit != s.sessions.end() && !sit->second->closed)
        out->session = sit->second;
      if (out->group->queue_handle) {
        auto qit = s.queues.find(out->group->queue_handle);
        if (qit != s.queues.end() && !qit->second->closed)
          out->queue = qit->second;
      }
    }
  } else if (out->reg->queue_handle) {
    auto qit = s.queues.find(out->reg->queue_handle);
    if (qit != s.queues.end() && !qit->second->closed) out->queue = qit->second;
  }
  return true;
}

// Parse a complete request head (without the blank-line terminator
// counted separately in head_bytes). False = malformed; *status is the
// error response to send before closing.
bool parse_head(const std::string& text, ParsedHead* out, int* status) {
  *status = 400;
  const size_t line_end = text.find("\r\n");
  const std::string line =
      line_end == std::string::npos ? text : text.substr(0, line_end);
  const size_t sp1 = line.find(' ');
  const size_t sp2 =
      sp1 == std::string::npos ? std::string::npos : line.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
  out->method = line.substr(0, sp1);
  out->target = line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::string version = line.substr(sp2 + 1);
  if (out->method.empty() || out->target.empty()) return false;
  for (char c : out->method)
    if (c <= ' ' || c >= 0x7F) return false;
  if (version == "HTTP/1.1") {
    out->version_major = 1;
    out->version_minor = 1;
    out->keep_alive = true;
  } else if (version == "HTTP/1.0") {
    out->version_major = 1;
    out->version_minor = 0;
    out->keep_alive = false;
  } else if (version.compare(0, 5, "HTTP/") == 0) {
    *status = 505;
    return false;
  } else {
    return false;
  }
  // Absolute-form target: strip scheme://authority, keep it as Host.
  std::string target = out->target;
  std::string absolute_host;
  const size_t scheme = target.find("://");
  if (scheme != std::string::npos) {
    const size_t slash = target.find('/', scheme + 3);
    absolute_host = target.substr(
        scheme + 3,
        (slash == std::string::npos ? target.size() : slash) - scheme - 3);
    target = slash == std::string::npos ? "/" : target.substr(slash);
  }
  const size_t q = target.find('?');
  out->path = percent_decode(
      q == std::string::npos ? target : target.substr(0, q));
  if (out->path.empty()) out->path = "/";
  out->query = q == std::string::npos ? "" : target.substr(q);

  size_t pos = line_end == std::string::npos ? text.size() : line_end + 2;
  while (pos < text.size()) {
    const size_t end = text.find("\r\n", pos);
    const std::string hline =
        text.substr(pos, (end == std::string::npos ? text.size() : end) - pos);
    pos = end == std::string::npos ? text.size() : end + 2;
    if (hline.empty()) break;
    if (hline[0] == ' ' || hline[0] == '\t') return false;  // obs-fold
    const size_t colon = hline.find(':');
    if (colon == std::string::npos || colon == 0) return false;
    std::string name = hline.substr(0, colon);
    std::string value = hline.substr(colon + 1);
    const size_t vstart = value.find_first_not_of(" \t");
    const size_t vend = value.find_last_not_of(" \t");
    value = vstart == std::string::npos
                ? ""
                : value.substr(vstart, vend - vstart + 1);
    for (char c : name)
      if (c <= ' ' || c >= 0x7F || c == ':') return false;
    out->headers.emplace_back(name, value);
  }
  for (const auto& h : out->headers) {
    const std::string lname = lower_of(h.first);
    if (lname == "host") {
      std::string host = h.second;
      const size_t colon = host.rfind(':');
      if (colon != std::string::npos &&
          host.find(']') == std::string::npos)
        host = host.substr(0, colon);
      out->host = lower_of(host);
    } else if (lname == "content-length") {
      long long value = 0;
      if (h.second.empty()) return false;
      for (char c : h.second) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + (c - '0');
        if (value > (1LL << 40)) return false;
      }
      if (out->content_length >= 0 && out->content_length != value)
        return false;
      out->content_length = value;
    } else if (lname == "transfer-encoding") {
      if (iequals(h.second, "chunked")) {
        out->chunked = true;
      } else {
        *status = 501;
        return false;
      }
    } else if (lname == "expect") {
      if (iequals(h.second, "100-continue")) out->expect_continue = true;
    } else if (lname == "connection") {
      const std::string v = lower_of(h.second);
      if (v.find("close") != std::string::npos) out->keep_alive = false;
      if (v.find("keep-alive") != std::string::npos) out->keep_alive = true;
    }
  }
  if (out->host.empty() && !absolute_host.empty()) {
    std::string host = absolute_host;
    const size_t colon = host.rfind(':');
    if (colon != std::string::npos) host = host.substr(0, colon);
    out->host = lower_of(host);
  }
  if (out->chunked && out->content_length >= 0) return false;
  return true;
}

const char* reason_phrase(int status) {
  switch (status) {
    case 100: return "Continue";
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 307: return "Temporary Redirect";
    case 308: return "Permanent Redirect";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 414: return "URI Too Long";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default: return "";
  }
}

// The stack's own error response (404 no-route, 503 unbound/inactive/
// full, 400 malformed). Returns whether the connection may stay open.
bool send_stack_error(const std::shared_ptr<Conn>& conn, int status,
                      bool keep_alive, u32 verbosity,
                      const std::string& detail) {
  std::string body;
  if (status == 503 && verbosity == 2 && !detail.empty())
    body = detail + "\n";
  char head[512];
  snprintf(head, sizeof(head),
           "HTTP/1.1 %d %s\r\nContent-Length: %zu\r\n%s\r\n", status,
           reason_phrase(status), body.size(),
           keep_alive ? "" : "Connection: close\r\n");
  bool complete = false;
  conn_send_all(conn, std::string(head) + body, nullptr, &complete);
  return complete && keep_alive;
}

// Read more wire bytes into conn->buf. 1 = bytes, 0 = timeout slice,
// -1 = EOF/error/closed.
int conn_fill(const std::shared_ptr<Conn>& conn, int timeout_ms) {
  sock_t fd;
  {
    std::lock_guard<std::mutex> lk(conn->mu);
    fd = conn->fd;
    if (conn->closed) return -1;
  }
  if (fd == HTTP_INVALID_SOCK) return -1;
  const int ready = sock_wait(fd, true, timeout_ms);
  if (ready == 0) return 0;
  if (ready < 0) return -1;
  char tmp[16384];
  int n;
  {
    std::lock_guard<std::mutex> lk(conn->mu);
    if (conn->fd != fd) return -1;
    n = static_cast<int>(recv(fd, tmp, sizeof(tmp), 0));
  }
  if (n <= 0) return -1;
  conn->buf.append(tmp, static_cast<size_t>(n));
  conn->last_activity = std::chrono::steady_clock::now();
  return 1;
}

enum class HeadResult { kComplete, kEof, kStashed, kShutdown, kTooLarge, kTimeout };
// Read one request head from a claimed connection. Other readable
// listeners/connections stash this conn back to idle (kStashed) so a
// slow or silent client cannot starve real requests; the caller then
// re-polls. *head_text excludes the blank-line terminator.
HeadResult read_head(const std::shared_ptr<Conn>& conn,
                     const std::shared_ptr<Queue>& queue, int header_wait_s,
                     std::string* head_text, size_t* head_bytes) {
  using namespace std::chrono;
  const auto start = steady_clock::now();
  bool any_data = !conn->buf.empty();
  for (;;) {
    const size_t term = conn->buf.find("\r\n\r\n");
    if (term != std::string::npos) {
      *head_text = conn->buf.substr(0, term);
      *head_bytes = term + 4;
      conn->buf.erase(0, term + 4);
      return HeadResult::kComplete;
    }
    if (conn->buf.size() > 65536) return HeadResult::kTooLarge;
    {
      std::lock_guard<std::mutex> lk(state().mu);
      if (queue->closed || queue->shutdown) return HeadResult::kShutdown;
      // A pending request for our queue beats waiting on this client.
      for (const auto& kv : state().requests) {
        const auto& req = kv.second;
        if (!req->delivered && !req->cancelled &&
            req->queue_handle == queue->handle)
          return HeadResult::kStashed;
      }
    }
    if (any_data &&
        duration_cast<seconds>(steady_clock::now() - start).count() >=
            header_wait_s)
      return HeadResult::kTimeout;
    const int filled = conn_fill(conn, 100);
    if (filled < 0) return HeadResult::kEof;
    if (filled > 0) {
      any_data = true;
      continue;
    }
    // Nothing from this client this slice: if another listener or
    // idle connection is readable, stash and let the caller poll.
    std::vector<sock_t> fds;
    {
      std::lock_guard<std::mutex> lk(state().mu);
      for (const auto& reg : state().registrations)
        if (reg->listener && !reg->listener->dead)
          fds.push_back(reg->listener->fd);
      for (const auto& kv : state().conns) {
        const auto& other = kv.second;
        if (other != conn && !other->claimed && !other->closed &&
            other->fd != HTTP_INVALID_SOCK)
          fds.push_back(other->fd);
      }
    }
    for (sock_t fd : fds)
      if (fd != HTTP_INVALID_SOCK && sock_wait(fd, true, 0) > 0)
        return HeadResult::kStashed;
  }
}

// ---- request entity-body stream ----
void maybe_send_continue(const std::shared_ptr<Request>& req,
                         const std::shared_ptr<Conn>& conn) {
  if (!req->head.expect_continue || req->continue_sent) return;
  req->continue_sent = true;
  bool complete = false;
  conn_send_all(conn, std::string("HTTP/1.1 100 Continue\r\n\r\n"), req,
                &complete);
}

// Read up to cap entity-body bytes. Blocking, in slices, honouring
// cancel/shutdown and the entity-body timeout; idle_grace_ms > 0
// returns a partial read after that much silence once some bytes are
// in hand (COPY_BODY semantics). k_success with *got == 0 means the
// body is fully consumed (req->body_eof).
u32 read_body(const std::shared_ptr<Request>& req,
              const std::shared_ptr<Conn>& conn,
              const std::shared_ptr<Queue>& queue, char* dst, size_t cap,
              size_t* got, int entity_timeout_s, int idle_grace_ms) {
  using namespace std::chrono;
  *got = 0;
  if (cap == 0 || req->body_eof) return k_success;
  maybe_send_continue(req, conn);
  const auto start = steady_clock::now();
  auto last_data = start;
  auto wait_more = [&]() -> int {
    // 1 = filled, 0 = give up (timeout/grace), -1 = aborted/EOF error
    for (;;) {
      {
        std::lock_guard<std::mutex> lk(state().mu);
        if (req->cancelled || queue->closed || queue->shutdown) return -1;
      }
      const auto now = steady_clock::now();
      if (duration_cast<seconds>(now - start).count() >= entity_timeout_s)
        return 0;
      if (idle_grace_ms > 0 && *got > 0 &&
          duration_cast<milliseconds>(now - last_data).count() >=
              idle_grace_ms)
        return 0;
      const int filled = conn_fill(conn, 100);
      if (filled > 0) {
        last_data = steady_clock::now();
        return 1;
      }
      if (filled < 0) return -1;
    }
  };
  while (*got < cap && !req->body_eof) {
    if (!req->body_chunked) {
      if (req->body_cl_remaining <= 0) {
        req->body_eof = true;
        break;
      }
      const size_t avail = conn->buf.size();
      if (avail == 0) {
        const int w = wait_more();
        if (w == 0) break;
        if (w < 0)
          return *got ? k_success
                      : http_fail("HttpReceiveRequestEntityBody",
                                  k_operation_aborted,
                                  "ERROR_OPERATION_ABORTED (connection "
                                  "closed or queue shut down mid-body)");
        continue;
      }
      const size_t take = std::min(
          {avail, cap - *got,
           static_cast<size_t>(req->body_cl_remaining)});
      memcpy(dst + *got, conn->buf.data(), take);
      conn->buf.erase(0, take);
      *got += take;
      req->body_cl_remaining -= static_cast<long long>(take);
      if (req->body_cl_remaining == 0) req->body_eof = true;
      continue;
    }
    // Chunked transfer coding.
    if (req->chunk_size_pending) {
      const size_t eol = conn->buf.find("\r\n");
      if (eol == std::string::npos) {
        if (conn->buf.size() > 8192) return k_invalid_parameter;
        const int w = wait_more();
        if (w == 0) break;
        if (w < 0)
          return *got ? k_success : k_operation_aborted;
        continue;
      }
      const std::string line = conn->buf.substr(0, eol);
      conn->buf.erase(0, eol + 2);
      u64 size = 0;
      bool any = false;
      for (char c : line) {
        if (c == ';') break;  // chunk extensions ignored
        const int d = hex_digit(c);
        if (d < 0) return k_invalid_parameter;
        size = size * 16 + static_cast<u64>(d);
        any = true;
        if (size > (1ull << 40)) return k_invalid_parameter;
      }
      if (!any) return k_invalid_parameter;
      req->chunk_remaining = size;
      req->chunk_size_pending = false;
      if (size == 0) {
        // Trailer section: lines until a blank line.
        for (;;) {
          const size_t tend = conn->buf.find("\r\n");
          if (tend == std::string::npos) {
            const int w = wait_more();
            if (w <= 0) return *got ? k_success : k_operation_aborted;
            continue;
          }
          const bool blank = tend == 0;
          conn->buf.erase(0, tend + 2);
          if (blank) break;
        }
        req->body_eof = true;
      }
      continue;
    }
    if (req->chunk_remaining == 0) {
      // Consume the CRLF after chunk data.
      if (conn->buf.size() < 2) {
        const int w = wait_more();
        if (w == 0) break;
        if (w < 0) return *got ? k_success : k_operation_aborted;
        continue;
      }
      if (conn->buf.compare(0, 2, "\r\n") != 0) return k_invalid_parameter;
      conn->buf.erase(0, 2);
      req->chunk_size_pending = true;
      continue;
    }
    const size_t avail = conn->buf.size();
    if (avail == 0) {
      const int w = wait_more();
      if (w == 0) break;
      if (w < 0) return *got ? k_success : k_operation_aborted;
      continue;
    }
    const size_t take =
        std::min({avail, cap - *got, static_cast<size_t>(req->chunk_remaining)});
    memcpy(dst + *got, conn->buf.data(), take);
    conn->buf.erase(0, take);
    *got += take;
    req->chunk_remaining -= take;
  }
  return k_success;
}

bool body_exists(const std::shared_ptr<Request>& req) {
  if (req->body_eof) return false;
  if (req->body_chunked) return true;
  return req->body_cl_remaining > 0;
}

// ---- HTTP_REQUEST serialization into the guest buffer ----
struct HeaderSplit {
  std::map<int, std::string> known;
  std::vector<std::pair<std::string, std::string>> unknown;
};
HeaderSplit split_headers(const ParsedHead& head) {
  HeaderSplit out;
  for (const auto& h : head.headers) {
    const int id = known_header_id(true, h.first);
    if (id < 0) {
      out.unknown.push_back(h);
    } else {
      auto it = out.known.find(id);
      if (it == out.known.end()) {
        out.known[id] = h.second;
      } else {
        it->second += (id == 25 ? "; " : ", ");  // Cookie joins with "; "
        it->second += h.second;
      }
    }
  }
  if (!head.host.empty() && !out.known.count(28))  // HttpHeaderHost
    out.known[28] = head.host;
  return out;
}

std::string cooked_full_url(const ParsedHead& head,
                            const std::shared_ptr<Conn>& conn) {
  std::string host = head.host;
  if (host.empty()) host = ipv4_text(conn->local.sin_addr.s_addr);
  std::string url = "http://" + host;
  const u16 port = ntohs(conn->local.sin_port);
  if (port != 80) url += ":" + std::to_string(port);
  url += head.path;
  url += head.query;
  return url;
}

size_t align8(size_t v) { return (v + 7) & ~static_cast<size_t>(7); }

size_t request_serialized_size(const std::shared_ptr<Request>& req,
                               const std::shared_ptr<Conn>& conn,
                               int queue_version, size_t copy_body_len) {
  const HeaderSplit split = split_headers(req->head);
  size_t total = queue_version >= 2 ? sizeof(GuestRequestV2)
                                    : sizeof(GuestRequestV1);
  total = align8(total);
  total += split.unknown.size() * sizeof(GuestUnknownHeader);
  if (copy_body_len > 0) total += sizeof(GuestDataChunk);
  total += 2 * sizeof(sockaddr_in);
  total += req->head.target.size() + 1;
  if (verb_id(req->head.method) == 1) total += req->head.method.size() + 1;
  for (const auto& kv : split.known) total += kv.second.size() + 1;
  for (const auto& h : split.unknown)
    total += h.first.size() + 1 + h.second.size() + 1;
  const std::string full = cooked_full_url(req->head, conn);
  const std::string host =
      req->head.host.empty() ? ipv4_text(conn->local.sin_addr.s_addr)
                             : req->head.host;
  total += (utf8_to_wide(full).size() + 1) * 2;
  total += (utf8_to_wide(host).size() + 1) * 2;
  total += (utf8_to_wide(req->head.path).size() + 1) * 2;
  total += (utf8_to_wide(req->head.query).size() + 1) * 2;
  total = align8(total);
  total += copy_body_len;
  return total;
}

// Fill buf with the request. On k_more_data, *bytes_out is the size
// needed and the request ID is written if it fits.
u32 serialize_request(const std::shared_ptr<Request>& req,
                      const std::shared_ptr<Conn>& conn,
                      const std::shared_ptr<Queue>& queue, void* buf,
                      u32 size, u32* bytes_out, const std::string& copy_body) {
  const size_t need =
      request_serialized_size(req, conn, queue->version, copy_body.size());
  if (size < need) {
    *bytes_out = static_cast<u32>(need);
    if (size >= offsetof(GuestRequestV1, request_id) + sizeof(u64)) {
      auto* early = static_cast<GuestRequestV1*>(buf);
      memset(buf, 0, std::min<size_t>(size, sizeof(GuestRequestV1)));
      early->connection_id = conn->id;
      early->request_id = req->id;
    }
    return k_more_data;
  }
  memset(buf, 0, need);
  auto* out = static_cast<GuestRequestV1*>(buf);
  char* cursor = static_cast<char*>(buf) +
                 align8(queue->version >= 2 ? sizeof(GuestRequestV2)
                                            : sizeof(GuestRequestV1));
  auto take = [&](size_t bytes) -> char* {
    char* p = cursor;
    cursor += bytes;
    return p;
  };
  auto put_cstr = [&](const std::string& s) -> const char* {
    char* p = take(s.size() + 1);
    memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    return p;
  };
  auto put_wstr = [&](const std::string& s, u16* length_bytes) -> const u16* {
    const std::vector<u16> wide = utf8_to_wide(s);
    auto* p = reinterpret_cast<u16*>(take((wide.size() + 1) * 2));
    memcpy(p, wide.data(), wide.size() * 2);
    p[wide.size()] = 0;
    *length_bytes = static_cast<u16>(wide.size() * 2);
    return p;
  };

  const HeaderSplit split = split_headers(req->head);
  GuestUnknownHeader* unknown_array = nullptr;
  if (!split.unknown.empty())
    unknown_array = reinterpret_cast<GuestUnknownHeader*>(
        take(split.unknown.size() * sizeof(GuestUnknownHeader)));
  GuestDataChunk* chunk_array = nullptr;
  if (!copy_body.empty())
    chunk_array =
        reinterpret_cast<GuestDataChunk*>(take(sizeof(GuestDataChunk)));
  auto* remote_addr = reinterpret_cast<sockaddr_in*>(take(sizeof(sockaddr_in)));
  auto* local_addr = reinterpret_cast<sockaddr_in*>(take(sizeof(sockaddr_in)));
  *remote_addr = conn->remote;
  *local_addr = conn->local;

  out->flags = body_exists(req) ? 0x1 : 0;  // MORE_ENTITY_BODY_EXISTS
  out->connection_id = conn->id;
  out->request_id = req->id;
  out->url_context = req->context;
  out->version_major = static_cast<u16>(req->head.version_major);
  out->version_minor = static_cast<u16>(req->head.version_minor);
  out->verb = verb_id(req->head.method);
  if (out->verb == 1) {
    out->unknown_verb_length = static_cast<u16>(req->head.method.size());
    out->p_unknown_verb = put_cstr(req->head.method);
  }
  out->raw_url_length = static_cast<u16>(req->head.target.size());
  out->p_raw_url = put_cstr(req->head.target);
  const std::string full = cooked_full_url(req->head, conn);
  const std::string host =
      req->head.host.empty() ? ipv4_text(conn->local.sin_addr.s_addr)
                             : req->head.host;
  out->cooked_url.p_full_url =
      put_wstr(full, &out->cooked_url.full_url_length);
  out->cooked_url.p_host = put_wstr(host, &out->cooked_url.host_length);
  out->cooked_url.p_abs_path =
      put_wstr(req->head.path, &out->cooked_url.abs_path_length);
  out->cooked_url.p_query_string =
      put_wstr(req->head.query, &out->cooked_url.query_string_length);
  out->address.p_remote_address = remote_addr;
  out->address.p_local_address = local_addr;
  out->headers.unknown_header_count =
      static_cast<u16>(split.unknown.size());
  out->headers.p_unknown_headers = unknown_array;
  for (size_t i = 0; i < split.unknown.size(); ++i) {
    unknown_array[i].name_length =
        static_cast<u16>(split.unknown[i].first.size());
    unknown_array[i].raw_value_length =
        static_cast<u16>(split.unknown[i].second.size());
    unknown_array[i].p_name = put_cstr(split.unknown[i].first);
    unknown_array[i].p_raw_value = put_cstr(split.unknown[i].second);
  }
  for (const auto& kv : split.known) {
    GuestKnownHeader& kh = out->headers.known_headers[kv.first];
    kh.raw_value_length = static_cast<u16>(kv.second.size());
    kh.p_raw_value = put_cstr(kv.second);
  }
  size_t buffered_body = conn->buf.size();
  if (!req->body_chunked && req->body_cl_remaining >= 0)
    buffered_body = std::min(
        buffered_body, static_cast<size_t>(req->body_cl_remaining));
  out->bytes_received = req->head.head_bytes + copy_body.size() +
                        (body_exists(req) ? buffered_body : 0);
  if (chunk_array) {
    out->entity_chunk_count = 1;
    out->p_entity_chunks = chunk_array;
  }
  out->raw_connection_id = conn->id;
  out->p_ssl_info = nullptr;
  if (queue->version >= 2) {
    auto* v2 = static_cast<GuestRequestV2*>(buf);
    v2->request_info_count = 0;
    v2->p_request_info = nullptr;
  }
  if (chunk_array) {
    cursor = static_cast<char*>(buf) + align8(static_cast<size_t>(
                                          cursor - static_cast<char*>(buf)));
    char* body_at = take(copy_body.size());
    memcpy(body_at, copy_body.data(), copy_body.size());
    chunk_array[0].data_chunk_type = 0;  // HttpDataChunkFromMemory
    chunk_array[0].from_memory.p_buffer = body_at;
    chunk_array[0].from_memory.buffer_length =
        static_cast<u32>(copy_body.size());
  }
  *bytes_out = static_cast<u32>(need);
  return k_success;
}

// Deliver a pending request into the guest buffer (COPY_BODY /
// FLUSH_BODY honoured). Marks delivered on success.
u32 deliver_request(const std::shared_ptr<Request>& req,
                    const std::shared_ptr<Conn>& conn,
                    const std::shared_ptr<Queue>& queue, u32 flags, void* buf,
                    u32 size, u32* bytes_out, const Props& props) {
  const int entity_timeout =
      timeout_seconds(props.timeouts.entity_body, 120);
  if ((flags & 0x2) && body_exists(req)) {  // HTTP_RECEIVE_REQUEST_FLAG_FLUSH_BODY
    char discard[8192];
    while (body_exists(req)) {
      size_t got = 0;
      const u32 rc = read_body(req, conn, queue, discard, sizeof(discard),
                               &got, entity_timeout, 0);
      if (rc != k_success || got == 0) {
        req->body_eof = true;
        req->head.keep_alive = false;
        break;
      }
    }
  }
  std::string copy_body;
  if ((flags & 0x1) && body_exists(req)) {  // HTTP_RECEIVE_REQUEST_FLAG_COPY_BODY
    const size_t head_need =
        request_serialized_size(req, conn, queue->version, 0);
    if (size > head_need + sizeof(GuestDataChunk)) {
      const size_t capacity = size - head_need - sizeof(GuestDataChunk);
      copy_body.resize(capacity);
      size_t got = 0;
      const u32 rc = read_body(req, conn, queue, copy_body.data(), capacity,
                               &got, entity_timeout, 250);
      if (rc != k_success) return rc;
      copy_body.resize(got);
    }
  }
  const u32 rc = serialize_request(req, conn, queue, buf, size, bytes_out,
                                   copy_body);
  if (rc == k_success) req->delivered = true;
  return rc;
}

bool head_has_body(const ParsedHead& head) {
  return head.chunked || head.content_length > 0;
}

std::shared_ptr<Request> make_request(const ParsedHead& head,
                                      const Route& route,
                                      const std::shared_ptr<Conn>& conn) {
  auto req = std::make_shared<Request>();
  req->id = mint_id(state(), k_tag_request);
  req->conn_id = conn->id;
  req->queue_handle = route.queue->handle;
  req->group_id = route.group ? route.group->id : 0;
  req->context = route.reg->context;
  req->head = head;
  req->body_chunked = head.chunked;
  req->body_cl_remaining = head.chunked ? 0 : std::max<long long>(head.content_length, 0);
  req->body_eof = !head.chunked && req->body_cl_remaining == 0;
  return req;
}

// Drop a request and its connection (cancel/close/abort paths).
// Caller does NOT hold state().mu.
void drop_request(const std::shared_ptr<Request>& req, bool close_connection) {
  std::shared_ptr<Conn> conn;
  {
    std::lock_guard<std::mutex> lk(state().mu);
    state().requests.erase(req->id);
    auto it = state().conns.find(req->conn_id);
    if (it != state().conns.end()) conn = it->second;
    if (conn && close_connection) close_conn_locked(conn);
    else if (conn) conn->claimed = false;
  }
}

u32 http_receive(u64 queue_handle, u64 request_id, u32 flags, void* buf,
                 u32 size, u32* bytes_out, void* overlapped) {
  if (bytes_out) *bytes_out = 0;
  if (overlapped)
    return not_supported("HttpReceiveHttpRequest",
                         "async overlapped receive is parked; synchronous "
                         "calls only");
  if (!buf || size == 0)
    return invalid_param("HttpReceiveHttpRequest", "request buffer is NULL");
  if (flags & ~0x3u)
    return invalid_param("HttpReceiveHttpRequest", "unknown receive flags");
  if (guest_is_pe32())
    return not_supported("HttpReceiveHttpRequest",
                         "HTTP_REQUEST inner pointers are 32-bit guest VAs "
                         "this bridge cannot translate yet");
  using namespace std::chrono;
  for (;;) {
    std::shared_ptr<Queue> queue;
    std::shared_ptr<Request> pending;
    std::shared_ptr<Conn> pending_conn;
    Props pending_props;
    std::vector<std::shared_ptr<Request>> expired;
    std::vector<std::shared_ptr<Listener>> listeners;
    std::vector<std::shared_ptr<Conn>> idle;
    {
      std::lock_guard<std::mutex> lk(state().mu);
      HttpState& s = state();
      auto qit = s.queues.find(queue_handle);
      if (qit == s.queues.end())
        return http_fail("HttpReceiveHttpRequest", k_invalid_handle,
                         "ERROR_INVALID_HANDLE (no such request queue)");
      queue = qit->second;
      if (queue->closed)
        return http_fail("HttpReceiveHttpRequest", k_invalid_handle,
                         "ERROR_INVALID_HANDLE (request queue is closed)");
      if (queue->shutdown)
        return http_fail("HttpReceiveHttpRequest", k_operation_aborted,
                         "ERROR_OPERATION_ABORTED (request queue shut down)");
      if (request_id != 0) {
        auto rit = s.requests.find(request_id);
        if (rit == s.requests.end() ||
            rit->second->queue_handle != queue_handle ||
            rit->second->delivered || rit->second->cancelled)
          return invalid_param("HttpReceiveHttpRequest",
                               "request ID is not a pending request on "
                               "this queue");
        pending = rit->second;
      } else {
        for (const auto& kv : s.requests) {
          const auto& req = kv.second;
          if (!req->delivered && !req->cancelled &&
              req->queue_handle == queue_handle &&
              (!pending || req->queued_at < pending->queued_at))
            pending = req;
        }
      }
      if (pending) {
        auto cit = s.conns.find(pending->conn_id);
        if (cit != s.conns.end()) pending_conn = cit->second;
        std::shared_ptr<Group> group;
        std::shared_ptr<Session> session;
        if (pending->group_id) {
          auto git = s.groups.find(pending->group_id);
          if (git != s.groups.end()) {
            group = git->second;
            auto sit = s.sessions.find(group->session_id);
            if (sit != s.sessions.end()) session = sit->second;
          }
        }
        pending_props = effective_props(queue, group, session);
      }
      // Expire requests that waited in a queue too long (503), and
      // reap idle keep-alive connections.
      const auto now = steady_clock::now();
      for (const auto& kv : s.requests) {
        const auto& req = kv.second;
        if (req->delivered || req->cancelled) continue;
        auto rq = s.queues.find(req->queue_handle);
        const int limit = rq == s.queues.end()
                              ? 120
                              : timeout_seconds(
                                    rq->second->props.timeouts.request_queue,
                                    120);
        if (duration_cast<seconds>(now - req->queued_at).count() >= limit)
          expired.push_back(req);
      }
      for (const auto& req : expired) s.requests.erase(req->id);
      const int idle_limit =
          timeout_seconds(queue->props.timeouts.idle_connection, 120);
      std::vector<std::shared_ptr<Conn>> reap;
      for (const auto& kv : s.conns) {
        const auto& conn = kv.second;
        if (!conn->claimed && !conn->closed && conn->buf.empty() &&
            duration_cast<seconds>(now - conn->last_activity).count() >=
                idle_limit)
          reap.push_back(conn);
      }
      for (const auto& conn : reap) close_conn_locked(conn);
      if (!pending) {
        for (const auto& reg : s.registrations) {
          if (reg->listener && !reg->listener->dead &&
              std::find(listeners.begin(), listeners.end(), reg->listener) ==
                  listeners.end()) {
            reg->listener->users++;
            listeners.push_back(reg->listener);
          }
        }
        for (const auto& kv : s.conns) {
          const auto& conn = kv.second;
          if (!conn->claimed && !conn->closed &&
              conn->fd != HTTP_INVALID_SOCK)
            idle.push_back(conn);
        }
      }
    }
    for (const auto& req : expired) {
      std::shared_ptr<Conn> conn;
      {
        std::lock_guard<std::mutex> lk(state().mu);
        auto it = state().conns.find(req->conn_id);
        if (it != state().conns.end()) conn = it->second;
      }
      if (conn) {
        const bool keep = req->head.keep_alive && !body_exists(req);
        send_stack_error(conn, 503, keep, 1,
                         "request waited in queue too long");
        std::lock_guard<std::mutex> lk(state().mu);
        if (keep) conn->claimed = false;
        else close_conn_locked(conn);
      }
    }
    if (pending) {
      if (!pending_conn) {
        drop_request(pending, false);
        return http_fail("HttpReceiveHttpRequest", k_operation_aborted,
                         "ERROR_OPERATION_ABORTED (connection went away "
                         "before the request was received)");
      }
      const u32 rc = deliver_request(pending, pending_conn, queue, flags, buf,
                                     size, bytes_out, pending_props);
      if (rc == k_operation_aborted) drop_request(pending, true);
      return rc;
    }
    // A pipelined request already read into an idle connection's
    // buffer will never make the socket readable again: take it now.
    std::shared_ptr<Conn> ready_conn;
    for (const auto& conn : idle) {
      if (!conn->buf.empty() && !conn->closed) {
        std::lock_guard<std::mutex> lk(state().mu);
        if (!conn->claimed) {
          conn->claimed = true;
          ready_conn = conn;
        }
        break;
      }
    }
    std::shared_ptr<Listener> ready_listener;
    if (!ready_conn) {
      fd_set set;
      FD_ZERO(&set);
      sock_t max_fd = 0;
      for (const auto& listener : listeners) {
        FD_SET(listener->fd, &set);
        if (listener->fd > max_fd) max_fd = listener->fd;
      }
      for (const auto& conn : idle) {
        std::lock_guard<std::mutex> lk(conn->mu);
        if (conn->fd != HTTP_INVALID_SOCK) {
          FD_SET(conn->fd, &set);
          if (conn->fd > max_fd) max_fd = conn->fd;
        }
      }
      timeval tv{0, 100000};
#ifdef _WIN32
      const int ready = select(0, &set, nullptr, nullptr, &tv);
#else
      const int ready =
          select(static_cast<int>(max_fd) + 1, &set, nullptr, nullptr, &tv);
#endif
      if (ready > 0) {
        for (const auto& conn : idle) {
          std::lock_guard<std::mutex> lk(conn->mu);
          if (conn->fd != HTTP_INVALID_SOCK && FD_ISSET(conn->fd, &set)) {
            ready_conn = conn;
            break;
          }
        }
        if (!ready_conn)
          for (const auto& listener : listeners)
            if (FD_ISSET(listener->fd, &set)) {
              ready_listener = listener;
              break;
            }
      }
    }
    {
      std::lock_guard<std::mutex> lk(state().mu);
      for (const auto& listener : listeners) {
        if (--listener->users == 0 && listener->dead &&
            listener->fd != HTTP_INVALID_SOCK) {
          sock_close(listener->fd);
          listener->fd = HTTP_INVALID_SOCK;
        }
      }
    }
    if (!ready_listener && !ready_conn) continue;
    std::shared_ptr<Conn> conn;
    if (ready_conn) {
      std::lock_guard<std::mutex> lk(state().mu);
      if (ready_conn->closed) continue;
      ready_conn->claimed = true;
      conn = ready_conn;
    } else {
      sockaddr_in remote{};
#ifdef _WIN32
      int remote_len = sizeof(remote);
#else
      socklen_t remote_len = sizeof(remote);
#endif
      const sock_t fd = accept(ready_listener->fd,
                               reinterpret_cast<sockaddr*>(&remote),
                               &remote_len);
      if (fd == HTTP_INVALID_SOCK) continue;
      conn = std::make_shared<Conn>();
      conn->fd = fd;
      conn->remote = remote;
      sockaddr_in local{};
#ifdef _WIN32
      int local_len = sizeof(local);
#else
      socklen_t local_len = sizeof(local);
#endif
      if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &local_len) ==
          0)
        conn->local = local;
      else {
        conn->local.sin_family = AF_INET;
        conn->local.sin_addr.s_addr = ready_listener->bind_ip;
        conn->local.sin_port = htons(ready_listener->port);
      }
      conn->claimed = true;
      std::lock_guard<std::mutex> lk(state().mu);
      conn->id = mint_id(state(), k_tag_conn);
      state().conns[conn->id] = conn;
    }
    const int header_wait =
        timeout_seconds(queue->props.timeouts.header_wait, 120);
    std::string head_text;
    size_t head_bytes = 0;
    const HeadResult hr =
        read_head(conn, queue, header_wait, &head_text, &head_bytes);
    if (hr == HeadResult::kStashed || hr == HeadResult::kShutdown) {
      std::lock_guard<std::mutex> lk(state().mu);
      conn->claimed = false;
      continue;
    }
    if (hr == HeadResult::kEof) {
      std::lock_guard<std::mutex> lk(state().mu);
      close_conn_locked(conn);
      continue;
    }
    if (hr == HeadResult::kTooLarge || hr == HeadResult::kTimeout) {
      send_stack_error(conn, hr == HeadResult::kTimeout ? 408 : 431, false, 1,
                       "");
      std::lock_guard<std::mutex> lk(state().mu);
      close_conn_locked(conn);
      continue;
    }
    ParsedHead head;
    head.head_bytes = head_bytes;
    int error_status = 400;
    if (!parse_head(head_text, &head, &error_status)) {
      send_stack_error(conn, error_status, false, 1, "");
      std::lock_guard<std::mutex> lk(state().mu);
      close_conn_locked(conn);
      continue;
    }
    Route route;
    Props props;
    int stack_status = 0;
    std::string stack_detail;
    std::shared_ptr<Request> req;
    {
      std::lock_guard<std::mutex> lk(state().mu);
      if (!route_request(head, ntohs(conn->local.sin_port), &route)) {
        stack_status = 404;
      } else {
        props = effective_props(route.queue, route.group, route.session);
        if (!route.queue) {
          stack_status = 503;
          stack_detail = "URL group is not bound to a request queue";
        } else if (route.queue->shutdown) {
          stack_status = 503;
          stack_detail = "request queue is shut down";
        } else if (props.state != 0) {
          stack_status = 503;
          stack_detail = "server session/URL group is inactive";
        } else {
          size_t queued = 0;
          for (const auto& kv : state().requests)
            if (kv.second->queue_handle == route.queue->handle &&
                !kv.second->cancelled)
              ++queued;
          if (queued >= props.queue_length) {
            stack_status = 503;
            stack_detail = "request queue is full";
          } else {
            req = make_request(head, route, conn);
            state().requests[req->id] = req;
          }
        }
      }
    }
    if (stack_status != 0) {
      const bool keep = head.keep_alive && !head_has_body(head);
      send_stack_error(conn, stack_status, keep, props.verbosity,
                       stack_detail);
      std::lock_guard<std::mutex> lk(state().mu);
      if (keep) conn->claimed = false;
      else close_conn_locked(conn);
      continue;
    }
    if (route.queue->handle != queue_handle) continue;  // for another queue
    const u32 rc =
        deliver_request(req, conn, queue, flags, buf, size, bytes_out, props);
    if (rc == k_operation_aborted) drop_request(req, true);
    return rc;
  }
}

// ---- sending responses ----
bool header_text_clean(const std::string& s) {
  for (char c : s)
    if (c == '\r' || c == '\n' || c == '\0') return false;
  return true;
}
bool header_name_clean(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s)
    if (c <= ' ' || c >= 0x7F || c == ':') return false;
  return true;
}
std::string guest_cstr(const char* p, u16 length, bool* ok) {
  *ok = true;
  if (!p) {
    if (length != 0) *ok = false;
    return "";
  }
  if (length == 0) {
    size_t n = 0;
    while (n < 65536 && p[n]) ++n;
    if (n >= 65536) *ok = false;
    return std::string(p, n);
  }
  return std::string(p, length);
}
// Concatenate FromMemory chunks. Other chunk types are parked named.
u32 collect_chunks(const GuestDataChunk* chunks, u16 count, std::string* body,
                   const char* what) {
  body->clear();
  if (count > 0 && !chunks)
    return invalid_param(what, "entity chunk count without chunk array");
  for (u16 i = 0; i < count; ++i) {
    const GuestDataChunk& chunk = chunks[i];
    if (chunk.data_chunk_type != 0) {  // not HttpDataChunkFromMemory
      return not_supported(what,
                           "file-handle/fragment-cache entity chunks are "
                           "parked; FromMemory only");
    }
    if (chunk.from_memory.buffer_length > 0 &&
        !chunk.from_memory.p_buffer)
      return invalid_param(what, "entity chunk buffer is NULL");
    body->append(static_cast<const char*>(chunk.from_memory.p_buffer),
                 chunk.from_memory.buffer_length);
  }
  return k_success;
}
std::shared_ptr<Conn> conn_of(const std::shared_ptr<Request>& req) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().conns.find(req->conn_id);
  return it == state().conns.end() ? nullptr : it->second;
}
// Final response is out: retire the request, recycle or close the conn.
void finish_request(const std::shared_ptr<Request>& req, bool close_conn) {
  std::lock_guard<std::mutex> lk(state().mu);
  state().requests.erase(req->id);
  auto it = state().conns.find(req->conn_id);
  if (it == state().conns.end()) return;
  if (close_conn) close_conn_locked(it->second);
  else it->second->claimed = false;
}
std::string chunk_frame(const std::string& body) {
  if (body.empty()) return "";
  char size_line[32];
  snprintf(size_line, sizeof(size_line), "%zx\r\n", body.size());
  return std::string(size_line) + body + "\r\n";
}
std::string final_chunk(
    const std::vector<std::pair<std::string, std::string>>& trailers) {
  std::string out = "0\r\n";
  for (const auto& t : trailers) out += t.first + ": " + t.second + "\r\n";
  out += "\r\n";
  return out;
}

struct SendContext {
  std::shared_ptr<Queue> queue;
  std::shared_ptr<Request> req;
  std::shared_ptr<Conn> conn;
};
u32 lookup_send_context(u64 queue_handle, u64 request_id, const char* what,
                        SendContext* out) {
  std::lock_guard<std::mutex> lk(state().mu);
  HttpState& s = state();
  auto qit = s.queues.find(queue_handle);
  if (qit == s.queues.end() || qit->second->closed)
    return http_fail(what, k_invalid_handle,
                     "ERROR_INVALID_HANDLE (no such request queue)");
  auto rit = s.requests.find(request_id);
  if (rit == s.requests.end() || rit->second->queue_handle != queue_handle)
    return invalid_param(what, "request ID is not outstanding on this queue");
  if (rit->second->cancelled)
    return http_fail(what, k_operation_aborted,
                     "ERROR_OPERATION_ABORTED (request was cancelled)");
  out->queue = qit->second;
  out->req = rit->second;
  auto cit = s.conns.find(out->req->conn_id);
  if (cit != s.conns.end()) out->conn = cit->second;
  if (!out->conn)
    return http_fail(what, k_operation_aborted,
                     "ERROR_OPERATION_ABORTED (connection is gone)");
  return k_success;
}

u32 http_send_response(u64 queue_handle, u64 request_id, u32 flags,
                       void* response, void* cache_policy, u32* bytes_out,
                       void* overlapped, void* log_data) {
  if (bytes_out) *bytes_out = 0;
  if (overlapped)
    return not_supported("HttpSendHttpResponse",
                         "async overlapped send is parked; synchronous "
                         "calls only");
  if (!response)
    return invalid_param("HttpSendHttpResponse", "response is NULL");
  if (flags & 0x20u)
    return not_supported("HttpSendHttpResponse",
                         "PROCESS_RANGES range processing is parked");
  if (flags & 0x40u)
    return not_supported("HttpSendHttpResponse",
                         "OPAQUE upgrade responses are parked");
  if (flags & ~0x4Fu)
    return invalid_param("HttpSendHttpResponse", "unknown send flags");
  if (guest_is_pe32())
    return not_supported("HttpSendHttpResponse",
                         "HTTP_RESPONSE inner pointers are 32-bit guest "
                         "VAs this bridge cannot translate yet");
  if (cache_policy) {
    const u32 policy_type = *static_cast<const u32*>(cache_policy);
    if (policy_type != 0)  // not HttpCachePolicyNocache
      return not_supported("HttpSendHttpResponse",
                           "kernel response caching is parked; Nocache "
                           "only");
  }
  if (log_data)
    log_once("HttpSendHttpResponse",
             "log data ignored (HTTP logging is parked; response is "
             "still sent)");
  SendContext ctx;
  const u32 lookup = lookup_send_context(queue_handle, request_id,
                                         "HttpSendHttpResponse", &ctx);
  if (lookup != k_success) return lookup;
  const auto& req = ctx.req;
  if (!req->delivered)
    return invalid_param("HttpSendHttpResponse",
                         "request has not been received yet");
  if (req->response_started)
    return invalid_param("HttpSendHttpResponse",
                         "response already started; use "
                         "HttpSendResponseEntityBody");
  const auto* resp = static_cast<const GuestResponseV1*>(response);
  if (ctx.queue->version >= 2) {
    const auto* resp2 = static_cast<const GuestResponseV2*>(response);
    if (resp2->response_info_count > 0)
      return not_supported("HttpSendHttpResponse",
                           "response info (auth/multiple known headers) "
                           "is parked");
  }
  if (resp->status_code < 100 || resp->status_code > 999)
    return invalid_param("HttpSendHttpResponse", "status code out of range");
  bool ok = true;
  std::string reason =
      guest_cstr(resp->p_reason, resp->reason_length, &ok);
  if (!ok || !header_text_clean(reason))
    return invalid_param("HttpSendHttpResponse", "reason phrase invalid");
  if (reason.empty() && !resp->p_reason)
    reason = reason_phrase(resp->status_code);

  std::vector<std::pair<std::string, std::string>> headers;
  long long app_content_length = -1;
  bool app_chunked = false;
  bool app_connection = false;
  for (int i = 0; i < k_resp_header_count; ++i) {
    const GuestKnownHeader& kh = resp->headers.known_headers[i];
    if (!kh.p_raw_value && kh.raw_value_length == 0) continue;
    const std::string value =
        guest_cstr(kh.p_raw_value, kh.raw_value_length, &ok);
    if (!ok || !header_text_clean(value))
      return invalid_param("HttpSendHttpResponse",
                           "known header value invalid");
    const std::string name = known_header_name(false, i);
    if (i == 11) {  // Content-Length
      long long parsed = 0;
      if (value.empty()) return invalid_param("HttpSendHttpResponse",
                                              "Content-Length invalid");
      for (char c : value) {
        if (c < '0' || c > '9')
          return invalid_param("HttpSendHttpResponse",
                               "Content-Length invalid");
        parsed = parsed * 10 + (c - '0');
      }
      app_content_length = parsed;
    }
    if (i == 6 && iequals(value, "chunked")) app_chunked = true;
    if (i == 1) app_connection = true;
    headers.emplace_back(name, value);
  }
  if (resp->headers.unknown_header_count > 0 &&
      !resp->headers.p_unknown_headers)
    return invalid_param("HttpSendHttpResponse",
                         "unknown header count without array");
  for (u16 i = 0; i < resp->headers.unknown_header_count; ++i) {
    const GuestUnknownHeader& uh = resp->headers.p_unknown_headers[i];
    const std::string name = guest_cstr(uh.p_name, uh.name_length, &ok);
    const std::string value =
        guest_cstr(uh.p_raw_value, uh.raw_value_length, &ok);
    if (!ok || !header_name_clean(name) || !header_text_clean(value))
      return invalid_param("HttpSendHttpResponse",
                           "unknown header invalid");
    if (iequals(name, "Connection")) app_connection = true;
    headers.emplace_back(name, value);
  }
  std::vector<std::pair<std::string, std::string>> trailers;
  if (resp->headers.trailer_count > 0 && !resp->headers.p_trailers)
    return invalid_param("HttpSendHttpResponse",
                         "trailer count without array");
  for (u16 i = 0; i < resp->headers.trailer_count; ++i) {
    const GuestUnknownHeader& th = resp->headers.p_trailers[i];
    const std::string name = guest_cstr(th.p_name, th.name_length, &ok);
    const std::string value =
        guest_cstr(th.p_raw_value, th.raw_value_length, &ok);
    if (!ok || !header_name_clean(name) || !header_text_clean(value))
      return invalid_param("HttpSendHttpResponse", "trailer invalid");
    trailers.emplace_back(name, value);
  }
  std::string body;
  const u32 chunk_rc = collect_chunks(resp->p_entity_chunks,
                                      resp->entity_chunk_count, &body,
                                      "HttpSendHttpResponse");
  if (chunk_rc != k_success) return chunk_rc;

  const bool more = (flags & 0x2) != 0;  // MORE_DATA
  const bool disconnect = (flags & 0x1) != 0;
  const bool bodyless_status = resp->status_code < 200 ||
                               resp->status_code == 204 ||
                               resp->status_code == 304;
  const bool head_request = req->head.method == "HEAD";
  const bool suppress_body = bodyless_status || head_request;
  bool chunked = false;
  long long cl_remaining = -1;
  if (!suppress_body) {
    if (app_content_length >= 0) {
      if (static_cast<long long>(body.size()) > app_content_length)
        return invalid_param("HttpSendHttpResponse",
                             "entity body exceeds Content-Length");
      cl_remaining = app_content_length -
                     static_cast<long long>(body.size());
      if (!more && cl_remaining > 0)
        return invalid_param("HttpSendHttpResponse",
                             "final response is short of its "
                             "Content-Length; set MORE_DATA or send the "
                             "rest");
    } else if (app_chunked || more) {
      chunked = true;
    }
  }
  if (!trailers.empty() && !chunked && more)
    return invalid_param("HttpSendHttpResponse",
                         "trailers need chunked framing (no "
                         "Content-Length)");
  const bool unread_body = body_exists(req);
  const bool close_after =
      disconnect || !req->head.keep_alive || (!more && unread_body);

  int resp_major = 1, resp_minor = 1;
  if (resp->version_major != 0 || resp->version_minor != 0) {
    if (resp->version_major != 1 || resp->version_minor > 1)
      return invalid_param("HttpSendHttpResponse",
                           "response HTTP version must be 1.0 or 1.1");
    resp_major = resp->version_major;
    resp_minor = resp->version_minor;
  }
  std::string wire;
  char status_line[256];
  snprintf(status_line, sizeof(status_line), "HTTP/%d.%d %u %s\r\n",
           resp_major, resp_minor, resp->status_code, reason.c_str());
  wire += status_line;
  for (const auto& h : headers) wire += h.first + ": " + h.second + "\r\n";
  if (!suppress_body && app_content_length < 0 && !chunked)
    wire += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  if (chunked && !app_chunked)
    wire += "Transfer-Encoding: chunked\r\n";
  if (close_after && !app_connection) wire += "Connection: close\r\n";
  if (!close_after && req->head.version_minor == 0 && !app_connection)
    wire += "Connection: keep-alive\r\n";
  wire += "\r\n";
  if (!suppress_body) {
    wire += chunked ? chunk_frame(body) : body;
    if (chunked && !more) wire += final_chunk(trailers);
  }
  bool complete = false;
  const u64 sent = conn_send_all(ctx.conn, wire, req, &complete);
  if (bytes_out) *bytes_out = static_cast<u32>(sent);
  if (!complete) {
    finish_request(req, true);
    return http_fail("HttpSendHttpResponse", k_operation_aborted,
                     "ERROR_OPERATION_ABORTED (connection lost while "
                     "sending the response)");
  }
  req->response_started = true;
  req->chunked_response = chunked;
  req->response_cl_remaining = cl_remaining;
  req->trailers = trailers;
  if (more) return k_success;
  req->response_final = true;
  finish_request(req, close_after);
  return k_success;
}

u32 http_send_entity_body(u64 queue_handle, u64 request_id, u32 flags,
                          u16 chunk_count, void* chunks, u32* bytes_out,
                          void* overlapped, void* log_data) {
  if (bytes_out) *bytes_out = 0;
  if (overlapped)
    return not_supported("HttpSendResponseEntityBody",
                         "async overlapped send is parked; synchronous "
                         "calls only");
  if (flags & ~0xFu)
    return invalid_param("HttpSendResponseEntityBody", "unknown send flags");
  if (guest_is_pe32())
    return not_supported("HttpSendResponseEntityBody",
                         "entity chunk inner pointers are 32-bit guest "
                         "VAs this bridge cannot translate yet");
  if (log_data)
    log_once("HttpSendResponseEntityBody",
             "log data ignored (HTTP logging is parked; body is still "
             "sent)");
  SendContext ctx;
  const u32 lookup = lookup_send_context(queue_handle, request_id,
                                         "HttpSendResponseEntityBody", &ctx);
  if (lookup != k_success) return lookup;
  const auto& req = ctx.req;
  if (!req->response_started || req->response_final)
    return invalid_param("HttpSendResponseEntityBody",
                         "no response in progress for this request");
  std::string body;
  const u32 chunk_rc = collect_chunks(
      static_cast<const GuestDataChunk*>(chunks), chunk_count, &body,
      "HttpSendResponseEntityBody");
  if (chunk_rc != k_success) return chunk_rc;
  const bool more = (flags & 0x2) != 0;
  const bool disconnect = (flags & 0x1) != 0;
  if (!req->chunked_response && req->response_cl_remaining >= 0) {
    if (static_cast<long long>(body.size()) > req->response_cl_remaining)
      return invalid_param("HttpSendResponseEntityBody",
                           "entity body exceeds Content-Length");
    if (!more &&
        static_cast<long long>(body.size()) < req->response_cl_remaining)
      return invalid_param("HttpSendResponseEntityBody",
                           "final entity body is short of its "
                           "Content-Length");
  }
  const bool suppress_body = req->head.method == "HEAD";
  std::string wire =
      suppress_body ? "" : (req->chunked_response ? chunk_frame(body) : body);
  if (req->chunked_response && !more && !suppress_body)
    wire += final_chunk(req->trailers);
  bool complete = false;
  const u64 sent = conn_send_all(ctx.conn, wire, req, &complete);
  if (bytes_out) *bytes_out = static_cast<u32>(sent);
  if (!complete) {
    finish_request(req, true);
    return http_fail("HttpSendResponseEntityBody", k_operation_aborted,
                     "ERROR_OPERATION_ABORTED (connection lost while "
                     "sending the entity body)");
  }
  if (req->response_cl_remaining >= 0)
    req->response_cl_remaining -= static_cast<long long>(body.size());
  if (more) return k_success;
  req->response_final = true;
  finish_request(req, disconnect || !req->head.keep_alive ||
                          body_exists(req));
  return k_success;
}

// ---- lifecycle / management ----
bool server_initialized() {
  std::lock_guard<std::mutex> lk(state().mu);
  return state().init_server > 0;
}
u32 require_initialized(const char* what) {
  if (server_initialized()) return k_success;
  return invalid_param(what,
                       "HttpInitialize(HTTP_INITIALIZE_SERVER) has not "
                       "been called");
}
// Caller holds state().mu.
void teardown_locked() {
  HttpState& s = state();
  for (auto& kv : s.queues) {
    kv.second->shutdown = true;
    kv.second->closed = true;
  }
  for (auto& kv : s.sessions) kv.second->closed = true;
  for (auto& kv : s.groups) kv.second->closed = true;
  for (auto& kv : s.requests) kv.second->cancelled = true;
  while (!s.registrations.empty())
    remove_registration_locked(s.registrations.front());
  std::vector<std::shared_ptr<Conn>> conns;
  for (auto& kv : s.conns) conns.push_back(kv.second);
  for (const auto& conn : conns) close_conn_locked(conn);
  s.requests.clear();
  s.queue_names.clear();
}

bool http_flags_valid(u32 flags) {
  return flags != 0 && (flags & ~0x3u) == 0;
}
u32 http_initialize(u32 version, u32 flags, void* reserved) {
  const u32 major = version & 0xFFFFu;
  const u32 minor = version >> 16;
  if (!((major == 1 || major == 2) && minor == 0) ||
      !http_flags_valid(flags) || reserved != nullptr)
    return invalid_param("HttpInitialize",
                         "version must be 1.0 or 2.0, flags SERVER/CONFIG, "
                         "reserved NULL");
  if ((flags & 0x1) && !sock_init_once())
    return http_fail("HttpInitialize", k_not_enough_memory,
                     "ERROR_NOT_ENOUGH_MEMORY (socket subsystem init "
                     "failed)");
  std::lock_guard<std::mutex> lk(state().mu);
  if (flags & 0x1) state().init_server++;
  if (flags & 0x2) state().init_config++;
  return k_success;
}
u32 http_terminate(u32 flags, void* reserved) {
  if (!http_flags_valid(flags) || reserved != nullptr)
    return invalid_param("HttpTerminate",
                         "flags SERVER/CONFIG, reserved NULL");
  std::lock_guard<std::mutex> lk(state().mu);
  HttpState& s = state();
  if (((flags & 0x1) && s.init_server == 0) ||
      ((flags & 0x2) && s.init_config == 0))
    return invalid_param("HttpTerminate",
                         "HttpTerminate without matching HttpInitialize");
  if (flags & 0x1) s.init_server--;
  if (flags & 0x2) s.init_config--;
  if (s.init_server == 0) teardown_locked();
  return k_success;
}

u32 create_queue(int version, const u16* name, u32 flags, void** handle_out,
                 const char* what) {
  if (handle_out) *handle_out = nullptr;
  if (!handle_out) return invalid_param(what, "handle out-pointer is NULL");
  const u32 init = require_initialized(what);
  if (init != k_success) return init;
  if (flags & 0x2u)
    return not_supported(what,
                         "controller/delegation request queues are parked");
  if (flags & ~0x1u) return invalid_param(what, "unknown queue flags");
  std::string queue_name;
  if (name && !wide_to_utf8(name, &queue_name))
    return invalid_param(what, "queue name invalid");
  std::lock_guard<std::mutex> lk(state().mu);
  HttpState& s = state();
  if (!queue_name.empty()) {
    auto it = s.queue_names.find(queue_name);
    if (it != s.queue_names.end()) {
      if (flags & 0x1u) {  // OPEN_EXISTING
        *handle_out = reinterpret_cast<void*>(
            static_cast<uintptr_t>(it->second));
        return k_success;
      }
      return http_fail(what, k_already_exists,
                       "ERROR_ALREADY_EXISTS (named request queue already "
                       "exists; use OPEN_EXISTING)");
    }
    if (flags & 0x1u)
      return http_fail(what, k_file_not_found,
                       "ERROR_FILE_NOT_FOUND (OPEN_EXISTING named queue "
                       "does not exist)");
  } else if (flags & 0x1u) {
    return invalid_param(what, "OPEN_EXISTING needs a queue name");
  }
  auto queue = std::make_shared<Queue>();
  queue->handle = mint_id(s, k_tag_queue);
  queue->version = version;
  queue->name = queue_name;
  s.queues[queue->handle] = queue;
  if (!queue_name.empty()) s.queue_names[queue_name] = queue->handle;
  *handle_out =
      reinterpret_cast<void*>(static_cast<uintptr_t>(queue->handle));
  return k_success;
}
u64 handle_value(void* handle) {
  return static_cast<u64>(reinterpret_cast<uintptr_t>(handle));
}

// Caller holds state().mu. Drops requests queued on `queue`, returning
// their connections for a 503 outside the lock.
std::vector<std::shared_ptr<Request>> drop_queue_requests_locked(
    u64 queue_handle, bool undelivered_only) {
  std::vector<std::shared_ptr<Request>> dropped;
  for (auto it = state().requests.begin(); it != state().requests.end();) {
    const auto& req = it->second;
    if (req->queue_handle == queue_handle &&
        (!undelivered_only || !req->delivered)) {
      req->cancelled = true;
      dropped.push_back(req);
      it = state().requests.erase(it);
    } else {
      ++it;
    }
  }
  return dropped;
}
void answer_dropped(const std::vector<std::shared_ptr<Request>>& dropped) {
  for (const auto& req : dropped) {
    std::shared_ptr<Conn> conn = conn_of(req);
    if (!conn) continue;
    if (!req->delivered)
      send_stack_error(conn, 503, false, 1, "request queue shut down");
    std::lock_guard<std::mutex> lk(state().mu);
    close_conn_locked(conn);
  }
}

u32 http_close_queue(void* handle) {
  std::vector<std::shared_ptr<Request>> dropped;
  {
    std::lock_guard<std::mutex> lk(state().mu);
    HttpState& s = state();
    auto it = s.queues.find(handle_value(handle));
    if (it == s.queues.end() || it->second->closed)
      return http_fail("HttpCloseRequestQueue", k_invalid_handle,
                       "ERROR_INVALID_HANDLE (no such request queue)");
    Queue& queue = *it->second;
    queue.closed = true;
    queue.shutdown = true;
    if (!queue.name.empty()) s.queue_names.erase(queue.name);
    for (auto& kv : s.groups)
      if (kv.second->queue_handle == queue.handle)
        kv.second->queue_handle = 0;
    std::vector<std::shared_ptr<Registration>> mine;
    for (const auto& reg : s.registrations)
      if (reg->queue_handle == queue.handle) mine.push_back(reg);
    for (const auto& reg : mine) remove_registration_locked(reg);
    dropped = drop_queue_requests_locked(queue.handle, false);
  }
  answer_dropped(dropped);
  return k_success;
}
u32 http_shutdown_queue(void* handle) {
  std::vector<std::shared_ptr<Request>> dropped;
  {
    std::lock_guard<std::mutex> lk(state().mu);
    auto it = state().queues.find(handle_value(handle));
    if (it == state().queues.end() || it->second->closed)
      return http_fail("HttpShutdownRequestQueue", k_invalid_handle,
                       "ERROR_INVALID_HANDLE (no such request queue)");
    it->second->shutdown = true;
    dropped = drop_queue_requests_locked(it->second->handle, true);
  }
  answer_dropped(dropped);
  return k_success;
}

u32 http_create_session(u32 version, u64* id_out, u32 reserved) {
  if (id_out) *id_out = 0;
  if (!id_out)
    return invalid_param("HttpCreateServerSession", "ID out-pointer is NULL");
  const u32 init = require_initialized("HttpCreateServerSession");
  if (init != k_success) return init;
  if ((version & 0xFFFFu) != 2 || (version >> 16) != 0 || reserved != 0)
    return invalid_param("HttpCreateServerSession",
                         "server sessions need HTTP API version 2.0 and "
                         "reserved 0");
  std::lock_guard<std::mutex> lk(state().mu);
  auto session = std::make_shared<Session>();
  session->id = mint_id(state(), k_tag_session);
  state().sessions[session->id] = session;
  *id_out = session->id;
  return k_success;
}
// Caller holds state().mu.
void close_group_locked(const std::shared_ptr<Group>& group) {
  group->closed = true;
  group->queue_handle = 0;
  std::vector<std::shared_ptr<Registration>> mine;
  for (const auto& reg : state().registrations)
    if (reg->group_id == group->id) mine.push_back(reg);
  for (const auto& reg : mine) remove_registration_locked(reg);
}
u32 http_close_session(u64 id) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().sessions.find(id);
  if (it == state().sessions.end() || it->second->closed)
    return invalid_param("HttpCloseServerSession",
                         "no such server session");
  it->second->closed = true;
  for (auto& kv : state().groups)
    if (kv.second->session_id == id && !kv.second->closed)
      close_group_locked(kv.second);
  return k_success;
}
u32 http_create_group(u64 session_id, u64* id_out, u32 reserved) {
  if (id_out) *id_out = 0;
  if (!id_out)
    return invalid_param("HttpCreateUrlGroup", "ID out-pointer is NULL");
  const u32 init = require_initialized("HttpCreateUrlGroup");
  if (init != k_success) return init;
  if (reserved != 0)
    return invalid_param("HttpCreateUrlGroup", "reserved must be 0");
  std::lock_guard<std::mutex> lk(state().mu);
  auto sit = state().sessions.find(session_id);
  if (sit == state().sessions.end() || sit->second->closed)
    return invalid_param("HttpCreateUrlGroup", "no such server session");
  auto group = std::make_shared<Group>();
  group->id = mint_id(state(), k_tag_group);
  group->session_id = session_id;
  state().groups[group->id] = group;
  *id_out = group->id;
  return k_success;
}
u32 http_close_group(u64 id) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().groups.find(id);
  if (it == state().groups.end() || it->second->closed)
    return invalid_param("HttpCloseUrlGroup", "no such URL group");
  close_group_locked(it->second);
  return k_success;
}

u32 add_url_common(u64 group_id, u64 queue_handle, const u16* url,
                   u64 context, const char* what) {
  const u32 init = require_initialized(what);
  if (init != k_success) return init;
  std::string url_text;
  if (!wide_to_utf8(url, &url_text))
    return invalid_param(what, "URL is NULL or too long");
  std::string host, prefix;
  u16 port = 80;
  const char* why = "";
  const u32 parsed = parse_registration_url(url_text, &host, &port, &prefix,
                                            &why);
  if (parsed != k_success)
    return parsed == k_not_supported ? not_supported(what, why)
                                     : invalid_param(what, why);
  u32 bind_ip = INADDR_ANY;
  if (!bind_address_for_host(host, &bind_ip))
    return invalid_param(what, "URL host does not resolve");
  std::lock_guard<std::mutex> lk(state().mu);
  HttpState& s = state();
  if (group_id) {
    auto git = s.groups.find(group_id);
    if (git == s.groups.end() || git->second->closed)
      return invalid_param(what, "no such URL group");
  } else {
    auto qit = s.queues.find(queue_handle);
    if (qit == s.queues.end() || qit->second->closed)
      return http_fail(what, k_invalid_handle,
                       "ERROR_INVALID_HANDLE (no such request queue)");
  }
  for (const auto& reg : s.registrations) {
    if (reg->host == host && reg->port == port &&
        iequals(reg->prefix, prefix))
      return http_fail(what, k_already_exists,
                       "ERROR_ALREADY_EXISTS (URL prefix already "
                       "registered)");
  }
  std::shared_ptr<Listener> listener;
  const u32 acquired = acquire_listener(bind_ip, port, &listener);
  if (acquired != k_success) return acquired;
  auto reg = std::make_shared<Registration>();
  reg->reg_id = mint_id(s, k_tag_reg);
  reg->host = host;
  reg->port = port;
  reg->prefix = prefix;
  reg->group_id = group_id;
  reg->queue_handle = queue_handle;
  reg->context = context;
  reg->listener = listener;
  s.registrations.push_back(reg);
  return k_success;
}
u32 remove_url_common(u64 group_id, u64 queue_handle, const u16* url,
                      u32 flags, const char* what) {
  std::lock_guard<std::mutex> lk(state().mu);
  HttpState& s = state();
  if (group_id) {
    auto git = s.groups.find(group_id);
    if (git == s.groups.end() || git->second->closed)
      return invalid_param(what, "no such URL group");
  } else {
    auto qit = s.queues.find(queue_handle);
    if (qit == s.queues.end() || qit->second->closed)
      return http_fail(what, k_invalid_handle,
                       "ERROR_INVALID_HANDLE (no such request queue)");
  }
  if (flags & 0x1u) {  // HTTP_URL_FLAG_REMOVE_ALL
    std::vector<std::shared_ptr<Registration>> mine;
    for (const auto& reg : s.registrations)
      if ((group_id && reg->group_id == group_id) ||
          (queue_handle && reg->queue_handle == queue_handle))
        mine.push_back(reg);
    for (const auto& reg : mine) remove_registration_locked(reg);
    return k_success;
  }
  if (flags != 0) return invalid_param(what, "unknown remove flags");
  std::string url_text;
  if (!wide_to_utf8(url, &url_text))
    return invalid_param(what, "URL is NULL or too long");
  std::string host, prefix;
  u16 port = 80;
  const char* why = "";
  if (parse_registration_url(url_text, &host, &port, &prefix, &why) !=
      k_success)
    return invalid_param(what, why);
  for (const auto& reg : s.registrations) {
    const bool mine = group_id ? reg->group_id == group_id
                               : reg->queue_handle == queue_handle;
    if (mine && reg->host == host && reg->port == port &&
        iequals(reg->prefix, prefix)) {
      remove_registration_locked(reg);
      return k_success;
    }
  }
  return http_fail(what, k_file_not_found,
                   "ERROR_FILE_NOT_FOUND (URL prefix is not registered "
                   "here)");
}

u32 http_cancel(u64 queue_handle, u64 request_id, void* overlapped) {
  if (overlapped)
    return not_supported("HttpCancelHttpRequest",
                         "async overlapped cancel is parked; synchronous "
                         "calls only");
  std::shared_ptr<Request> req;
  {
    std::lock_guard<std::mutex> lk(state().mu);
    auto qit = state().queues.find(queue_handle);
    if (qit == state().queues.end() || qit->second->closed)
      return http_fail("HttpCancelHttpRequest", k_invalid_handle,
                       "ERROR_INVALID_HANDLE (no such request queue)");
    auto rit = state().requests.find(request_id);
    if (rit == state().requests.end() ||
        rit->second->queue_handle != queue_handle)
      return invalid_param("HttpCancelHttpRequest",
                           "request ID is not outstanding on this queue");
    req = rit->second;
    req->cancelled = true;
    state().requests.erase(rit);
  }
  std::shared_ptr<Conn> conn = conn_of(req);
  if (conn) {
    if (!req->delivered)
      send_stack_error(conn, 503, false, 1, "request cancelled");
    std::lock_guard<std::mutex> lk(state().mu);
    close_conn_locked(conn);
  }
  return k_success;
}

u32 http_wait_disconnect(u64 queue_handle, u64 connection_id,
                         void* overlapped) {
  if (overlapped)
    return not_supported("HttpWaitForDisconnect",
                         "async overlapped wait is parked; synchronous "
                         "calls only");
  std::shared_ptr<Queue> queue;
  std::shared_ptr<Conn> conn;
  {
    std::lock_guard<std::mutex> lk(state().mu);
    auto qit = state().queues.find(queue_handle);
    if (qit == state().queues.end() || qit->second->closed)
      return http_fail("HttpWaitForDisconnect", k_invalid_handle,
                       "ERROR_INVALID_HANDLE (no such request queue)");
    queue = qit->second;
    auto cit = state().conns.find(connection_id);
    if (cit != state().conns.end()) {
      conn = cit->second;
    } else if (std::find(state().closed_conn_ids.begin(),
                         state().closed_conn_ids.end(),
                         connection_id) != state().closed_conn_ids.end()) {
      return k_success;  // already disconnected
    } else {
      return invalid_param("HttpWaitForDisconnect",
                           "no such connection");
    }
  }
  for (;;) {
    if (queue->closed || queue->shutdown)
      return http_fail("HttpWaitForDisconnect", k_operation_aborted,
                       "ERROR_OPERATION_ABORTED (request queue shut down)");
    bool gone = false;
    {
      std::lock_guard<std::mutex> lk(conn->mu);
      if (conn->closed || conn->fd == HTTP_INVALID_SOCK) {
        gone = true;
      } else if (sock_wait(conn->fd, true, 0) > 0) {
        char byte = 0;
        const int n = static_cast<int>(
            recv(conn->fd, &byte, 1, MSG_PEEK));
        if (n <= 0) gone = true;  // EOF or reset: peer is gone
      }
    }
    if (gone) {
      std::lock_guard<std::mutex> lk(state().mu);
      if (!conn->claimed) close_conn_locked(conn);
      return k_success;
    }
    // Sleep a slice without consuming pipelined request bytes.
    sock_t fd;
    {
      std::lock_guard<std::mutex> lk(conn->mu);
      fd = conn->fd;
    }
    if (fd != HTTP_INVALID_SOCK) sock_wait(fd, true, 100);
  }
}

u32 http_receive_entity_body(u64 queue_handle, u64 request_id, u32 flags,
                             void* buffer, u32 size, u32* bytes_out,
                             void* overlapped) {
  if (bytes_out) *bytes_out = 0;
  if (overlapped)
    return not_supported("HttpReceiveRequestEntityBody",
                         "async overlapped receive is parked; synchronous "
                         "calls only");
  if (!buffer || size == 0)
    return invalid_param("HttpReceiveRequestEntityBody",
                         "entity buffer is NULL");
  if (flags & ~0x1u)
    return invalid_param("HttpReceiveRequestEntityBody",
                         "unknown entity-body flags");
  SendContext ctx;
  const u32 lookup = lookup_send_context(queue_handle, request_id,
                                         "HttpReceiveRequestEntityBody",
                                         &ctx);
  if (lookup != k_success) return lookup;
  if (!ctx.req->delivered)
    return invalid_param("HttpReceiveRequestEntityBody",
                         "request has not been received yet");
  Props props;
  {
    std::lock_guard<std::mutex> lk(state().mu);
    std::shared_ptr<Group> group;
    std::shared_ptr<Session> session;
    if (ctx.req->group_id) {
      auto git = state().groups.find(ctx.req->group_id);
      if (git != state().groups.end()) {
        group = git->second;
        auto sit = state().sessions.find(group->session_id);
        if (sit != state().sessions.end()) session = sit->second;
      }
    }
    props = effective_props(ctx.queue, group, session);
  }
  size_t got = 0;
  const u32 rc = read_body(ctx.req, ctx.conn, ctx.queue,
                           static_cast<char*>(buffer), size, &got,
                           timeout_seconds(props.timeouts.entity_body, 120),
                           0);
  if (bytes_out) *bytes_out = static_cast<u32>(got);
  if (rc != k_success) return rc;
  if (got == 0 && ctx.req->body_eof)
    return http_fail("HttpReceiveRequestEntityBody", k_handle_eof,
                     "ERROR_HANDLE_EOF (entity body fully received)");
  return k_success;
}

// ---- properties (HTTP_SERVER_PROPERTY) ----
const char* property_name(u32 property) {
  static const char* const k_names[] = {
      "HttpServerAuthenticationProperty", "HttpServerLoggingProperty",
      "HttpServerQosProperty",            "HttpServerTimeoutsProperty",
      "HttpServerQueueLengthProperty",    "HttpServerStateProperty",
      "HttpServer503VerbosityProperty",   "HttpServerBindingProperty",
      "HttpServerExtendedAuthenticationProperty",
      "HttpServerListenEndpointProperty", "HttpServerChannelBindProperty",
      "HttpServerProtectionLevelProperty", "HttpServerDelegationProperty",
  };
  return property < 13 ? k_names[property] : "unknown property";
}
struct GuestTimeouts {
  u32 flags;
  u16 entity_body;
  u16 drain_entity_body;
  u16 request_queue;
  u16 idle_connection;
  u16 header_wait;
  u16 reserved;
  u32 min_send_rate;
};
static_assert(sizeof(GuestTimeouts) == 20, "HTTP_TIMEOUT_LIMIT_INFO");
struct GuestStateInfo {
  u32 flags;
  u32 state;
};

// `group` is non-null only for URL-group properties (binding).
u32 set_property(Props* props, const std::shared_ptr<Group>& group,
                 u32 property, void* info, u32 length, const char* what) {
  char why[192];
  switch (property) {
    case 3: {  // Timeouts
      if (!info || length < sizeof(GuestTimeouts))
        return invalid_param(what, "timeouts info too small");
      const auto* in = static_cast<const GuestTimeouts*>(info);
      if (!(in->flags & 0x1u)) {
        props->timeouts_set = false;
        props->timeouts = Timeouts();
        return k_success;
      }
      props->timeouts.entity_body = in->entity_body;
      props->timeouts.drain_entity_body = in->drain_entity_body;
      props->timeouts.request_queue = in->request_queue;
      props->timeouts.idle_connection = in->idle_connection;
      props->timeouts.header_wait = in->header_wait;
      props->timeouts.min_send_rate = in->min_send_rate;
      props->timeouts_set = true;
      return k_success;
    }
    case 4: {  // QueueLength (ULONG)
      if (!info || length < sizeof(u32))
        return invalid_param(what, "queue length info too small");
      const u32 value = *static_cast<const u32*>(info);
      if (value == 0 || value > 65535)
        return invalid_param(what, "queue length out of range");
      props->queue_length = value;
      props->queue_length_set = true;
      return k_success;
    }
    case 5: {  // State
      if (!info || length < sizeof(GuestStateInfo))
        return invalid_param(what, "state info too small");
      const auto* in = static_cast<const GuestStateInfo*>(info);
      if (!(in->flags & 0x1u)) {
        props->state_set = false;
        props->state = 0;
        return k_success;
      }
      if (in->state > 1) return invalid_param(what, "state value invalid");
      props->state = in->state;
      props->state_set = true;
      return k_success;
    }
    case 6: {  // 503Verbosity (ULONG enum)
      if (!info || length < sizeof(u32))
        return invalid_param(what, "503 verbosity info too small");
      const u32 value = *static_cast<const u32*>(info);
      if (value > 2)
        return invalid_param(what, "503 verbosity value invalid");
      props->verbosity = value;
      props->verbosity_set = true;
      return k_success;
    }
    case 7: {  // Binding (URL group only)
      if (!group)
        return invalid_param(what,
                             "binding property is only valid on a URL "
                             "group");
      const u32 need = guest_is_pe32() ? 8 : 16;
      if (!info || length < need)
        return invalid_param(what, "binding info too small");
      const u32 flags = *static_cast<const u32*>(info);
      u64 queue_handle = 0;
      if (guest_is_pe32()) {
        queue_handle =
            static_cast<const u32*>(info)[1];
      } else {
        queue_handle = static_cast<const u64*>(info)[1];
      }
      if (!(flags & 0x1u) || queue_handle == 0) {
        group->queue_handle = 0;
        return k_success;
      }
      auto qit = state().queues.find(queue_handle);
      if (qit == state().queues.end() || qit->second->closed)
        return http_fail(what, k_invalid_handle,
                         "ERROR_INVALID_HANDLE (binding target is not a "
                         "request queue)");
      group->queue_handle = queue_handle;
      return k_success;
    }
    default:
      if (property >= 13)
        return invalid_param(what, "unknown server property");
      snprintf(why, sizeof(why), "%s is parked", property_name(property));
      return not_supported(what, why);
  }
}
u32 query_property(const Props& props, const std::shared_ptr<Group>& group,
                   u32 property, void* info, u32 length, u32* return_length,
                   const char* what) {
  if (return_length) *return_length = 0;
  u32 need = 0;
  switch (property) {
    case 3: need = sizeof(GuestTimeouts); break;
    case 4: need = sizeof(u32); break;
    case 5: need = sizeof(GuestStateInfo); break;
    case 6: need = sizeof(u32); break;
    case 7:
      if (!group)
        return invalid_param(what,
                             "binding property is only valid on a URL "
                             "group");
      need = guest_is_pe32() ? 8 : 16;
      break;
    default:
      if (property >= 13)
        return invalid_param(what, "unknown server property");
      char why[192];
      snprintf(why, sizeof(why), "%s is parked", property_name(property));
      return not_supported(what, why);
  }
  if (return_length) *return_length = need;
  if (length < need)
    return http_fail(what, k_insufficient_buffer,
                     "ERROR_INSUFFICIENT_BUFFER (property buffer too "
                     "small; required size returned)");
  if (!info) return invalid_param(what, "property buffer is NULL");
  memset(info, 0, need);
  switch (property) {
    case 3: {
      auto* out = static_cast<GuestTimeouts*>(info);
      out->flags = props.timeouts_set ? 1 : 0;
      out->entity_body = props.timeouts.entity_body;
      out->drain_entity_body = props.timeouts.drain_entity_body;
      out->request_queue = props.timeouts.request_queue;
      out->idle_connection = props.timeouts.idle_connection;
      out->header_wait = props.timeouts.header_wait;
      out->min_send_rate = props.timeouts.min_send_rate;
      break;
    }
    case 4:
      *static_cast<u32*>(info) = props.queue_length;
      break;
    case 5: {
      auto* out = static_cast<GuestStateInfo*>(info);
      out->flags = props.state_set ? 1 : 0;
      out->state = props.state;
      break;
    }
    case 6:
      *static_cast<u32*>(info) = props.verbosity;
      break;
    case 7: {
      auto* words = static_cast<u32*>(info);
      words[0] = group->queue_handle ? 1 : 0;
      if (guest_is_pe32()) {
        words[1] = static_cast<u32>(group->queue_handle);
      } else {
        static_cast<u64*>(info)[1] = group->queue_handle;
      }
      break;
    }
  }
  return k_success;
}

}  // namespace

extern "C" {

u32 TRT_GUEST_ABI trt_http_HttpInitialize(u32 version, u32 flags,
                                          void* reserved) {
  return http_initialize(version, flags, reserved);
}
u32 TRT_GUEST_ABI trt_http_HttpTerminate(u32 flags, void* reserved) {
  return http_terminate(flags, reserved);
}
u32 TRT_GUEST_ABI trt_http_HttpCreateHttpHandle(void** handle_out,
                                                u32 reserved) {
  if (reserved != 0) {
    if (handle_out) *handle_out = nullptr;
    return invalid_param("HttpCreateHttpHandle", "reserved must be 0");
  }
  return create_queue(1, nullptr, 0, handle_out, "HttpCreateHttpHandle");
}
u32 TRT_GUEST_ABI trt_http_HttpCreateRequestQueue(u32 version,
                                                  const u16* name,
                                                  void* security, u32 flags,
                                                  void** handle_out) {
  if (security)
    log_once("HttpCreateRequestQueue",
             "security attributes ignored (no ACL model here; queue is "
             "still created)");
  if (!((version & 0xFFFFu) == 1 || (version & 0xFFFFu) == 2) ||
      (version >> 16) != 0) {
    if (handle_out) *handle_out = nullptr;
    return invalid_param("HttpCreateRequestQueue",
                         "version must be 1.0 or 2.0");
  }
  return create_queue(static_cast<int>(version & 0xFFFFu), name, flags,
                      handle_out, "HttpCreateRequestQueue");
}
u32 TRT_GUEST_ABI trt_http_HttpCloseRequestQueue(void* handle) {
  return http_close_queue(handle);
}
u32 TRT_GUEST_ABI trt_http_HttpShutdownRequestQueue(void* handle) {
  return http_shutdown_queue(handle);
}
u32 TRT_GUEST_ABI trt_http_HttpCreateServerSession(u32 version, u64* id_out,
                                                   u32 reserved) {
  return http_create_session(version, id_out, reserved);
}
u32 TRT_GUEST_ABI trt_http_HttpCloseServerSession(u64 id) {
  return http_close_session(id);
}
u32 TRT_GUEST_ABI trt_http_HttpCreateUrlGroup(u64 session_id, u64* id_out,
                                              u32 reserved) {
  return http_create_group(session_id, id_out, reserved);
}
u32 TRT_GUEST_ABI trt_http_HttpCloseUrlGroup(u64 id) {
  return http_close_group(id);
}
u32 TRT_GUEST_ABI trt_http_HttpAddUrlToUrlGroup(u64 group_id, const u16* url,
                                                u64 context, u32 reserved) {
  if (reserved != 0)
    return invalid_param("HttpAddUrlToUrlGroup", "reserved must be 0");
  return add_url_common(group_id, 0, url, context, "HttpAddUrlToUrlGroup");
}
u32 TRT_GUEST_ABI trt_http_HttpRemoveUrlFromUrlGroup(u64 group_id,
                                                     const u16* url,
                                                     u32 flags) {
  return remove_url_common(group_id, 0, url, flags,
                           "HttpRemoveUrlFromUrlGroup");
}
u32 TRT_GUEST_ABI trt_http_HttpAddUrl(void* queue, const u16* url,
                                      void* reserved) {
  if (reserved != nullptr)
    return invalid_param("HttpAddUrl", "reserved must be NULL");
  return add_url_common(0, handle_value(queue), url, 0, "HttpAddUrl");
}
u32 TRT_GUEST_ABI trt_http_HttpRemoveUrl(void* queue, const u16* url) {
  return remove_url_common(0, handle_value(queue), url, 0, "HttpRemoveUrl");
}
u32 TRT_GUEST_ABI trt_http_HttpReceiveHttpRequest(void* queue,
                                                  u64 request_id, u32 flags,
                                                  void* request, u32 size,
                                                  u32* bytes_out,
                                                  void* overlapped) {
  return http_receive(handle_value(queue), request_id, flags, request, size,
                      bytes_out, overlapped);
}
u32 TRT_GUEST_ABI trt_http_HttpReceiveRequestEntityBody(
    void* queue, u64 request_id, u32 flags, void* buffer, u32 size,
    u32* bytes_out, void* overlapped) {
  return http_receive_entity_body(handle_value(queue), request_id, flags,
                                  buffer, size, bytes_out, overlapped);
}
u32 TRT_GUEST_ABI trt_http_HttpSendHttpResponse(void* queue, u64 request_id,
                                                u32 flags, void* response,
                                                void* cache_policy,
                                                u32* bytes_out,
                                                void* reserved1, u32 reserved2,
                                                void* overlapped,
                                                void* log_data) {
  (void)reserved1;
  (void)reserved2;
  return http_send_response(handle_value(queue), request_id, flags, response,
                            cache_policy, bytes_out, overlapped, log_data);
}
u32 TRT_GUEST_ABI trt_http_HttpSendResponseEntityBody(
    void* queue, u64 request_id, u32 flags, u16 entity_chunk_count,
    void* entity_chunks, u32* bytes_out, void* overlapped, void* log_data) {
  return http_send_entity_body(handle_value(queue), request_id, flags,
                               entity_chunk_count, entity_chunks, bytes_out,
                               overlapped, log_data);
}
u32 TRT_GUEST_ABI trt_http_HttpCancelHttpRequest(void* queue,
                                                 u64 request_id,
                                                 void* overlapped) {
  return http_cancel(handle_value(queue), request_id, overlapped);
}
u32 TRT_GUEST_ABI trt_http_HttpWaitForDisconnect(void* queue,
                                                 u64 connection_id,
                                                 void* overlapped) {
  return http_wait_disconnect(handle_value(queue), connection_id, overlapped);
}
u32 TRT_GUEST_ABI trt_http_HttpSetUrlGroupProperty(u64 group_id, u32 property,
                                                   void* info, u32 length) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().groups.find(group_id);
  if (it == state().groups.end() || it->second->closed)
    return invalid_param("HttpSetUrlGroupProperty", "no such URL group");
  return set_property(&it->second->props, it->second, property, info, length,
                      "HttpSetUrlGroupProperty");
}
u32 TRT_GUEST_ABI trt_http_HttpQueryUrlGroupProperty(u64 group_id,
                                                     u32 property, void* info,
                                                     u32 length,
                                                     u32* return_length) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().groups.find(group_id);
  if (it == state().groups.end() || it->second->closed) {
    if (return_length) *return_length = 0;
    return invalid_param("HttpQueryUrlGroupProperty", "no such URL group");
  }
  return query_property(it->second->props, it->second, property, info, length,
                        return_length, "HttpQueryUrlGroupProperty");
}
u32 TRT_GUEST_ABI trt_http_HttpSetServerSessionProperty(u64 session_id,
                                                        u32 property,
                                                        void* info,
                                                        u32 length) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().sessions.find(session_id);
  if (it == state().sessions.end() || it->second->closed)
    return invalid_param("HttpSetServerSessionProperty",
                         "no such server session");
  return set_property(&it->second->props, nullptr, property, info, length,
                      "HttpSetServerSessionProperty");
}
u32 TRT_GUEST_ABI trt_http_HttpQueryServerSessionProperty(
    u64 session_id, u32 property, void* info, u32 length,
    u32* return_length) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().sessions.find(session_id);
  if (it == state().sessions.end() || it->second->closed) {
    if (return_length) *return_length = 0;
    return invalid_param("HttpQueryServerSessionProperty",
                         "no such server session");
  }
  return query_property(it->second->props, nullptr, property, info, length,
                        return_length, "HttpQueryServerSessionProperty");
}
u32 TRT_GUEST_ABI trt_http_HttpSetRequestQueueProperty(void* queue,
                                                       u32 property,
                                                       void* info,
                                                       u32 length) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().queues.find(handle_value(queue));
  if (it == state().queues.end() || it->second->closed)
    return http_fail("HttpSetRequestQueueProperty", k_invalid_handle,
                     "ERROR_INVALID_HANDLE (no such request queue)");
  return set_property(&it->second->props, nullptr, property, info, length,
                      "HttpSetRequestQueueProperty");
}
u32 TRT_GUEST_ABI trt_http_HttpQueryRequestQueueProperty(void* queue,
                                                         u32 property,
                                                         void* info,
                                                         u32 length,
                                                         u32* return_length) {
  std::lock_guard<std::mutex> lk(state().mu);
  auto it = state().queues.find(handle_value(queue));
  if (it == state().queues.end() || it->second->closed) {
    if (return_length) *return_length = 0;
    return http_fail("HttpQueryRequestQueueProperty", k_invalid_handle,
                     "ERROR_INVALID_HANDLE (no such request queue)");
  }
  return query_property(it->second->props, nullptr, property, info, length,
                        return_length, "HttpQueryRequestQueueProperty");
}

namespace {
const trt_named_fn k_httpapi[] = {
    {"HttpInitialize", (void*)&trt_http_HttpInitialize, TRT_IMPL_REAL},
    {"HttpTerminate", (void*)&trt_http_HttpTerminate, TRT_IMPL_REAL},
    {"HttpCreateHttpHandle", (void*)&trt_http_HttpCreateHttpHandle,
     TRT_IMPL_REAL},
    {"HttpCreateRequestQueue", (void*)&trt_http_HttpCreateRequestQueue,
     TRT_IMPL_REAL},
    {"HttpCloseRequestQueue", (void*)&trt_http_HttpCloseRequestQueue,
     TRT_IMPL_REAL},
    {"HttpShutdownRequestQueue", (void*)&trt_http_HttpShutdownRequestQueue,
     TRT_IMPL_REAL},
    {"HttpCreateServerSession", (void*)&trt_http_HttpCreateServerSession,
     TRT_IMPL_REAL},
    {"HttpCloseServerSession", (void*)&trt_http_HttpCloseServerSession,
     TRT_IMPL_REAL},
    {"HttpCreateUrlGroup", (void*)&trt_http_HttpCreateUrlGroup,
     TRT_IMPL_REAL},
    {"HttpCloseUrlGroup", (void*)&trt_http_HttpCloseUrlGroup, TRT_IMPL_REAL},
    {"HttpAddUrlToUrlGroup", (void*)&trt_http_HttpAddUrlToUrlGroup,
     TRT_IMPL_REAL},
    {"HttpRemoveUrlFromUrlGroup", (void*)&trt_http_HttpRemoveUrlFromUrlGroup,
     TRT_IMPL_REAL},
    {"HttpAddUrl", (void*)&trt_http_HttpAddUrl, TRT_IMPL_REAL},
    {"HttpRemoveUrl", (void*)&trt_http_HttpRemoveUrl, TRT_IMPL_REAL},
    {"HttpReceiveHttpRequest", (void*)&trt_http_HttpReceiveHttpRequest,
     TRT_IMPL_REAL},
    {"HttpReceiveRequestEntityBody",
     (void*)&trt_http_HttpReceiveRequestEntityBody, TRT_IMPL_REAL},
    {"HttpSendHttpResponse", (void*)&trt_http_HttpSendHttpResponse,
     TRT_IMPL_REAL},
    {"HttpSendResponseEntityBody",
     (void*)&trt_http_HttpSendResponseEntityBody, TRT_IMPL_REAL},
    {"HttpCancelHttpRequest", (void*)&trt_http_HttpCancelHttpRequest,
     TRT_IMPL_REAL},
    {"HttpWaitForDisconnect", (void*)&trt_http_HttpWaitForDisconnect,
     TRT_IMPL_REAL},
    {"HttpSetUrlGroupProperty", (void*)&trt_http_HttpSetUrlGroupProperty,
     TRT_IMPL_REAL},
    {"HttpQueryUrlGroupProperty", (void*)&trt_http_HttpQueryUrlGroupProperty,
     TRT_IMPL_REAL},
    {"HttpSetServerSessionProperty",
     (void*)&trt_http_HttpSetServerSessionProperty, TRT_IMPL_REAL},
    {"HttpQueryServerSessionProperty",
     (void*)&trt_http_HttpQueryServerSessionProperty, TRT_IMPL_REAL},
    {"HttpSetRequestQueueProperty",
     (void*)&trt_http_HttpSetRequestQueueProperty, TRT_IMPL_REAL},
    {"HttpQueryRequestQueueProperty",
     (void*)&trt_http_HttpQueryRequestQueueProperty, TRT_IMPL_REAL},
};
std::atomic<bool> g_httpapi_registered{false};
}  // namespace

int trt_bridge_register_httpapi(void) {
  bool expected = false;
  if (!g_httpapi_registered.compare_exchange_strong(expected, true)) return 0;
  trt_module_register("httpapi.dll", TRT_ROUTE_BUILTIN, k_httpapi,
                      (int)(sizeof(k_httpapi) / sizeof(k_httpapi[0])));
  return 0;
}

}  // extern "C"
