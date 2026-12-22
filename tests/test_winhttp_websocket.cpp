// tiramisu/tests/test_winhttp_websocket.cpp
// Loopback tests for the WinHTTP WebSocket client (bridge_winhttp.cpp):
// canonical upgrade flow (WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET +
// Sec-WebSocket-Accept validation), masked client framing, text/binary
// echo, fragmentation both ways, small-buffer delivery, ping/pong, close
// handshake + QueryCloseStatus from the peer's actual close frame, and
// honest failures (bad accept, non-101, masked server frame, wss named
// fail). The test runs its own RFC 6455 server on 127.0.0.1; no external
// network is touched.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../src/trt/trt.h"
#include "../src/trt/bridge_winhttp.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
}

static int g_pass = 0;
static int g_fail = 0;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (cond) {                                                                \
      ++g_pass;                                                                \
    } else {                                                                   \
      ++g_fail;                                                                \
      printf("  FAIL: %s (line %d)\n", msg, __LINE__);                         \
    }                                                                          \
  } while (0)

// ---- guest API surface ----
using OpenFn = void*(TRT_GUEST_ABI*)(const u16*, u32, const u16*, const u16*, u32);
using ConnectFn = void*(TRT_GUEST_ABI*)(void*, const u16*, u16, u32);
using OpenRequestFn = void*(TRT_GUEST_ABI*)(void*, const u16*, const u16*,
                                            const u16*, const u16*,
                                            const u16**, u32);
using SetOptionFn = int(TRT_GUEST_ABI*)(void*, u32, void*, u32);
using SendRequestFn = int(TRT_GUEST_ABI*)(void*, const u16*, u32, void*, u32,
                                          u32, uintptr_t);
using ReceiveResponseFn = int(TRT_GUEST_ABI*)(void*, void*);
using QueryHeadersFn = int(TRT_GUEST_ABI*)(void*, u32, const u16*, void*, u32*,
                                           u32*);
using CloseHandleFn = int(TRT_GUEST_ABI*)(void*);
using CompleteUpgradeFn = void*(TRT_GUEST_ABI*)(void*, uintptr_t);
using WsSendFn = int(TRT_GUEST_ABI*)(void*, u32, void*, u32);
using WsReceiveFn = int(TRT_GUEST_ABI*)(void*, void*, u32, u32*, u32*);
using WsCloseFn = int(TRT_GUEST_ABI*)(void*, u16, const void*, u32);
using WsQueryCloseFn = int(TRT_GUEST_ABI*)(void*, u16*, void*, u32, u32*);
using GetLastErrorFn = u32(TRT_GUEST_ABI*)(void);

static OpenFn pOpen;
static ConnectFn pConnect;
static OpenRequestFn pOpenRequest;
static SetOptionFn pSetOption;
static SendRequestFn pSendRequest;
static ReceiveResponseFn pReceiveResponse;
static QueryHeadersFn pQueryHeaders;
static CloseHandleFn pCloseHandle;
static CompleteUpgradeFn pCompleteUpgrade;
static WsSendFn pWsSend;
static WsReceiveFn pWsReceive;
static WsCloseFn pWsClose;
static WsCloseFn pWsShutdown;
static WsQueryCloseFn pWsQueryClose;
static GetLastErrorFn pGetLastError;

template <typename Fn>
static Fn sym(const char* mod, const char* name) {
  void* p = trt_resolve_export(mod, name, 0);
  if (!p) printf("  MISSING SYMBOL: %s!%s\n", mod, name);
  return reinterpret_cast<Fn>(p);
}

static void ascii_to_w(const char* s, u16* out, size_t cap) {
  size_t i = 0;
  for (; s[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)s[i];
  out[i] = 0;
}

// Buffer types (WINHTTP_WEB_SOCKET_*_BUFFER_TYPE).
enum {
  kBinaryMessage = 0,
  kBinaryFragment = 1,
  kUtf8Message = 2,
  kUtf8Fragment = 3,
  kClose = 4,
  kPing = 5,
  kPong = 6,
};
constexpr u32 kOptUpgrade = 114;  // WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET

// ---- server-side SHA-1 (independent of the bridge's; anchored to the
// RFC 6455 example vector in main) ----
static void srv_sha1(const unsigned char* msg, size_t len,
                     unsigned char digest[20]) {
  u32 h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  size_t total = ((len + 9 + 63) / 64) * 64;
  unsigned char* buf = (unsigned char*)calloc(1, total);
  memcpy(buf, msg, len);
  buf[len] = 0x80;
  u64 bits = (u64)len * 8;
  for (int i = 0; i < 8; ++i) buf[total - 1 - i] = (unsigned char)(bits >> (i * 8));
  for (size_t off = 0; off < total; off += 64) {
    u32 w[80];
    for (int i = 0; i < 16; ++i)
      w[i] = ((u32)buf[off + i * 4] << 24) | ((u32)buf[off + i * 4 + 1] << 16) |
             ((u32)buf[off + i * 4 + 2] << 8) | buf[off + i * 4 + 3];
    for (int i = 16; i < 80; ++i) {
      u32 v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
      w[i] = (v << 1) | (v >> 31);
    }
    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      u32 f, k;
      if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999u; }
      else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
      else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
      else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
      u32 tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
      e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
  }
  free(buf);
  for (int i = 0; i < 5; ++i) {
    digest[i * 4] = (unsigned char)(h[i] >> 24);
    digest[i * 4 + 1] = (unsigned char)(h[i] >> 16);
    digest[i * 4 + 2] = (unsigned char)(h[i] >> 8);
    digest[i * 4 + 3] = (unsigned char)h[i];
  }
}

static void srv_b64(const unsigned char* in, size_t len, char* out) {
  static const char* t =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  for (size_t i = 0; i < len; i += 3) {
    size_t n = len - i;
    u32 v = (u32)in[i] << 16;
    if (n > 1) v |= (u32)in[i + 1] << 8;
    if (n > 2) v |= in[i + 2];
    out[o++] = t[(v >> 18) & 63];
    out[o++] = t[(v >> 12) & 63];
    out[o++] = n > 1 ? t[(v >> 6) & 63] : '=';
    out[o++] = n > 2 ? t[v & 63] : '=';
  }
  out[o] = 0;
}

static void srv_accept(const char* key, char* out) {
  char joined[128];
  snprintf(joined, sizeof(joined), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
           key);
  unsigned char digest[20];
  srv_sha1((const unsigned char*)joined, strlen(joined), digest);
  srv_b64(digest, 20, out);
}

// ---- loopback server ----
struct server_state {
  int listen_fd;
  int scenario;  // 0 echo, 1 bad-accept, 2 http-200, 3 no-option-101,
                 // 4 masked-server, 5 server-close-first, 6 shutdown
  // observations
  int req_has_upgrade_headers;
  int req_has_key;
  int all_client_frames_masked;
  int saw_pong_p1;
  int close_code_seen;      // -1 none
  char close_reason_seen[128];
  int saw_eof_after_close;
};

static int read_exact_fd(int fd, void* buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = recv(fd, (char*)buf + got, len - got, 0);
    if (n <= 0) return 0;
    got += (size_t)n;
  }
  return 1;
}

static int send_all_fd(int fd, const void* buf, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = send(fd, (const char*)buf + sent, len - sent, 0);
    if (n <= 0) return 0;
    sent += (size_t)n;
  }
  return 1;
}

// Read one client frame; returns payload length or -1. Payload unmasked
// into buf (cap). Records masking in state.
static int srv_read_frame(server_state* st, int fd, int* fin, int* opcode,
                          char* buf, size_t cap) {
  unsigned char hdr[2];
  if (!read_exact_fd(fd, hdr, 2)) return -1;
  *fin = (hdr[0] & 0x80) != 0;
  *opcode = hdr[0] & 0x0F;
  int masked = (hdr[1] & 0x80) != 0;
  if (!masked) st->all_client_frames_masked = 0;
  u64 plen = hdr[1] & 0x7F;
  if (plen == 126) {
    unsigned char ext[2];
    if (!read_exact_fd(fd, ext, 2)) return -1;
    plen = ((u64)ext[0] << 8) | ext[1];
  } else if (plen == 127) {
    unsigned char ext[8];
    if (!read_exact_fd(fd, ext, 8)) return -1;
    plen = 0;
    for (int i = 0; i < 8; ++i) plen = (plen << 8) | ext[i];
  }
  unsigned char mask[4] = {0, 0, 0, 0};
  if (masked && !read_exact_fd(fd, mask, 4)) return -1;
  if (plen >= cap) return -1;
  if (plen > 0 && !read_exact_fd(fd, buf, (size_t)plen)) return -1;
  if (masked)
    for (u64 i = 0; i < plen; ++i) buf[i] ^= (char)mask[i & 3];
  buf[plen] = 0;
  return (int)plen;
}

static void srv_send_frame(int fd, int fin, int opcode, const void* payload,
                           size_t len, int masked) {
  unsigned char hdr[14];
  size_t hlen = 0;
  hdr[hlen++] = (unsigned char)((fin ? 0x80 : 0) | opcode);
  unsigned char mask_bit = masked ? 0x80 : 0;
  if (len < 126) {
    hdr[hlen++] = (unsigned char)(mask_bit | len);
  } else if (len <= 0xFFFF) {
    hdr[hlen++] = (unsigned char)(mask_bit | 126);
    hdr[hlen++] = (unsigned char)(len >> 8);
    hdr[hlen++] = (unsigned char)len;
  } else {
    hdr[hlen++] = (unsigned char)(mask_bit | 127);
    for (int i = 7; i >= 0; --i) hdr[hlen++] = (unsigned char)(len >> (i * 8));
  }
  static const unsigned char mask[4] = {0x12, 0x34, 0x56, 0x78};
  if (masked) {
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;
  }
  send_all_fd(fd, hdr, hlen);
  if (len > 0) {
    if (masked) {
      char tmp[1024];
      size_t off = 0;
      while (off < len) {
        size_t take = len - off;
        if (take > sizeof(tmp)) take = sizeof(tmp);
        for (size_t i = 0; i < take; ++i)
          tmp[i] = ((const char*)payload)[off + i] ^ (char)mask[(off + i) & 3];
        send_all_fd(fd, tmp, take);
        off += take;
      }
    } else {
      send_all_fd(fd, payload, len);
    }
  }
}

static int header_value(const char* req, const char* name, char* out,
                        size_t cap) {
  size_t nlen = strlen(name);
  const char* p = req;
  while (*p) {
    if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
      p += nlen + 1;
      while (*p == ' ' || *p == '\t') ++p;
      size_t i = 0;
      while (p[i] && p[i] != '\r' && p[i] != '\n' && i + 1 < cap) {
        out[i] = p[i];
        ++i;
      }
      out[i] = 0;
      return 1;
    }
    const char* nl = strchr(p, '\n');
    if (!nl) break;
    p = nl + 1;
  }
  return 0;
}

static void* server_thread(void* arg) {
  server_state* st = (server_state*)arg;
  int fd = accept(st->listen_fd, nullptr, nullptr);
  if (fd < 0) return nullptr;
  struct timeval tv = {10, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  char req[8192];
  size_t rlen = 0;
  req[0] = 0;
  while (rlen + 1 < sizeof(req) && !strstr(req, "\r\n\r\n")) {
    ssize_t n = recv(fd, req + rlen, sizeof(req) - 1 - rlen, 0);
    if (n <= 0) break;
    rlen += (size_t)n;
    req[rlen] = 0;
  }
  char key[128] = {0}, conn_hdr[128] = {0}, up_hdr[128] = {0}, ver[32] = {0};
  st->req_has_key = header_value(req, "Sec-WebSocket-Key", key, sizeof(key));
  header_value(req, "Connection", conn_hdr, sizeof(conn_hdr));
  header_value(req, "Upgrade", up_hdr, sizeof(up_hdr));
  header_value(req, "Sec-WebSocket-Version", ver, sizeof(ver));
  st->req_has_upgrade_headers =
      strcasestr(conn_hdr, "upgrade") && strcasestr(up_hdr, "websocket") &&
      strcmp(ver, "13") == 0;

  char resp[1024];
  if (st->scenario == 2) {
    snprintf(resp, sizeof(resp),
             "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n"
             "\r\nok");
    send_all_fd(fd, resp, strlen(resp));
    close(fd);
    return nullptr;
  }
  char accept_val[64];
  if (st->scenario == 1) {
    snprintf(accept_val, sizeof(accept_val), "AAAAAAAAAAAAAAAAAAAAAAAAAAA=");
  } else if (st->req_has_key) {
    srv_accept(key, accept_val);
  } else {
    snprintf(accept_val, sizeof(accept_val), "AAAAAAAAAAAAAAAAAAAAAAAAAAA=");
  }
  snprintf(resp, sizeof(resp),
           "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
           "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",
           accept_val);
  send_all_fd(fd, resp, strlen(resp));
  if (st->scenario == 1 || st->scenario == 3) {
    // Client must refuse; drain until it hangs up.
    char sink[256];
    while (recv(fd, sink, sizeof(sink), 0) > 0) {
    }
    close(fd);
    return nullptr;
  }

  char payload[8192];
  if (st->scenario == 4) {  // masked server frame: protocol violation
    srv_send_frame(fd, 1, 1, "masked!", 7, 1);
    int fin, opcode;
    int n = srv_read_frame(st, fd, &fin, &opcode, payload, sizeof(payload));
    if (n >= 2 && opcode == 8)
      st->close_code_seen =
          ((unsigned char)payload[0] << 8) | (unsigned char)payload[1];
    close(fd);
    return nullptr;
  }
  if (st->scenario == 5) {  // server initiates close
    char close_payload[64];
    close_payload[0] = (char)(1011 >> 8);
    close_payload[1] = (char)(1011 & 0xFF);
    memcpy(close_payload + 2, "going away", 10);
    srv_send_frame(fd, 1, 8, close_payload, 12, 0);
    int fin, opcode;
    int n = srv_read_frame(st, fd, &fin, &opcode, payload, sizeof(payload));
    if (n >= 2 && opcode == 8) {
      st->close_code_seen =
          ((unsigned char)payload[0] << 8) | (unsigned char)payload[1];
      if (n > 2) {
        memcpy(st->close_reason_seen, payload + 2, (size_t)n - 2);
        st->close_reason_seen[n - 2] = 0;
      }
    }
    char sink[64];
    st->saw_eof_after_close = recv(fd, sink, sizeof(sink), 0) <= 0;
    close(fd);
    return nullptr;
  }

  // Echo / shutdown scenarios: generic frame loop.
  char frag_buf[8192];
  size_t frag_len = 0;
  int frag_opcode = 0;
  for (;;) {
    int fin, opcode;
    int n = srv_read_frame(st, fd, &fin, &opcode, payload, sizeof(payload));
    if (n < 0) break;
    if (opcode == 8) {
      if (n >= 2)
        st->close_code_seen =
            ((unsigned char)payload[0] << 8) | (unsigned char)payload[1];
      if (n > 2) {
        memcpy(st->close_reason_seen, payload + 2, (size_t)n - 2);
        st->close_reason_seen[n - 2] = 0;
      }
      char close_payload[64];
      if (st->scenario == 6) {
        close_payload[0] = (char)(1001 >> 8);
        close_payload[1] = (char)(1001 & 0xFF);
        memcpy(close_payload + 2, "ack", 3);
        srv_send_frame(fd, 1, 8, close_payload, 5, 0);
      } else {
        close_payload[0] = (char)(1000 >> 8);
        close_payload[1] = (char)(1000 & 0xFF);
        memcpy(close_payload + 2, "peer-bye", 8);
        srv_send_frame(fd, 1, 8, close_payload, 10, 0);
      }
      char sink[64];
      st->saw_eof_after_close = recv(fd, sink, sizeof(sink), 0) <= 0;
      break;
    }
    if (opcode == 9) {  // ping -> pong
      srv_send_frame(fd, 1, 10, payload, (size_t)n, 0);
      continue;
    }
    if (opcode == 10) {  // pong
      if (n == 2 && memcmp(payload, "p1", 2) == 0) st->saw_pong_p1 = 1;
      continue;
    }
    // Data: reassemble fragmented messages, echo whole.
    if (opcode != 0) {
      frag_opcode = opcode;
      frag_len = 0;
    }
    memcpy(frag_buf + frag_len, payload, (size_t)n);
    frag_len += (size_t)n;
    if (!fin) continue;
    srv_send_frame(fd, 1, frag_opcode, frag_buf, frag_len, 0);
    if (frag_opcode == 1 && frag_len == 9 &&
        memcmp(frag_buf, "frag-ment", 9) == 0) {
      // Server-initiated sequence: fragmented binary, a text message the
      // client reads through a small buffer, then a ping.
      srv_send_frame(fd, 0, 2, "AB", 2, 0);
      srv_send_frame(fd, 1, 0, "CD", 2, 0);
      srv_send_frame(fd, 1, 1, "0123456789", 10, 0);
      srv_send_frame(fd, 1, 9, "p1", 2, 0);
    }
    frag_len = 0;
  }
  close(fd);
  return nullptr;
}

struct fixture {
  server_state st;
  pthread_t thread;
  u16 port;
};

static int fixture_start(fixture* f, int scenario) {
  memset(f, 0, sizeof(*f));
  f->st.scenario = scenario;
  f->st.all_client_frames_masked = 1;
  f->st.close_code_seen = -1;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(fd, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return 0;
  }
  socklen_t alen = sizeof(addr);
  getsockname(fd, (sockaddr*)&addr, &alen);
  f->port = ntohs(addr.sin_port);
  f->st.listen_fd = fd;
  pthread_create(&f->thread, nullptr, server_thread, &f->st);
  return 1;
}

static void fixture_join(fixture* f) {
  pthread_join(f->thread, nullptr);
  close(f->st.listen_fd);
}

// Open session/connect/request against the fixture; optionally set the
// upgrade option. Returns request handle (session/connect leaked to the
// caller's close list via out params).
static void* make_request(u16 port, const char* path, u32 flags,
                          int set_upgrade, void** session_out,
                          void** connect_out) {
  u16 agent[32], host[32], verb[8], obj[128];
  ascii_to_w("WsTest/1", agent, 32);
  ascii_to_w("127.0.0.1", host, 32);
  ascii_to_w("GET", verb, 8);
  ascii_to_w(path, obj, 128);
  void* session = pOpen(agent, 1, nullptr, nullptr, 0);  // NO_PROXY
  void* connect = session ? pConnect(session, host, port, 0) : nullptr;
  void* req = connect ? pOpenRequest(connect, verb, obj, nullptr, nullptr,
                                     nullptr, flags)
                      : nullptr;
  *session_out = session;
  *connect_out = connect;
  if (req && set_upgrade)
    CHECK(pSetOption(req, kOptUpgrade, nullptr, 0) == 1,
          "SetOption UPGRADE_TO_WEB_SOCKET");
  return req;
}

static void* upgrade(u16 port, const char* path, void** session_out,
                     void** connect_out, void** req_out) {
  void* req = make_request(port, path, 0, 1, session_out, connect_out);
  *req_out = req;
  if (!req) return nullptr;
  CHECK(pSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) == 1, "SendRequest");
  CHECK(pReceiveResponse(req, nullptr) == 1, "ReceiveResponse");
  u32 status = 0, slen = 4;
  CHECK(pQueryHeaders(req, 19 | 0x20000000u, nullptr, &status, &slen,
                      nullptr) == 1 &&
            status == 101,
        "status 101");
  void* ws = pCompleteUpgrade(req, 0);
  CHECK(ws != nullptr, "CompleteUpgrade");
  return ws;
}

static void close_all(void* ws, void* req, void* connect, void* session) {
  if (ws) pCloseHandle(ws);
  if (req) pCloseHandle(req);
  if (connect) pCloseHandle(connect);
  if (session) pCloseHandle(session);
}

static void test_echo() {
  printf("[echo]\n");
  fixture f;
  CHECK(fixture_start(&f, 0), "fixture start");
  void *session, *connect, *req;
  void* ws = upgrade(f.port, "/echo", &session, &connect, &req);
  if (!ws) { fixture_join(&f); return; }

  char buf[1024];
  u32 read = 0, type = 99;
  // QueryCloseStatus before any close: honest failure, no invented code.
  u16 code = 0;
  char reason[64];
  u32 consumed = 0;
  CHECK(pWsQueryClose(ws, &code, reason, sizeof(reason), &consumed) == 0 &&
            pGetLastError() == 12019,
        "QueryCloseStatus before close fails 12019");

  CHECK(pWsSend(ws, kUtf8Message, (void*)"hello", 5) == 1, "send text");
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 && read == 5 &&
            type == kUtf8Message && memcmp(buf, "hello", 5) == 0,
        "echo text");

  char big[300];
  for (int i = 0; i < 300; ++i) big[i] = (char)(i & 0xFF);
  CHECK(pWsSend(ws, kBinaryMessage, big, sizeof(big)) == 1,
        "send binary 300 (126 ext len)");
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 && read == 300 &&
            type == kBinaryMessage && memcmp(buf, big, 300) == 0,
        "echo binary 300");

  // Client-side fragmentation, server reassembles and echoes whole.
  CHECK(pWsSend(ws, kUtf8Fragment, (void*)"frag-", 5) == 1, "send frag 1");
  CHECK(pWsSend(ws, kUtf8Message, (void*)"ment", 4) == 1, "send frag final");
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 && read == 9 &&
            type == kUtf8Message && memcmp(buf, "frag-ment", 9) == 0,
        "echo reassembled");

  // Server-side fragmentation: fragment then continuation-as-message.
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 && read == 2 &&
            type == kBinaryFragment && memcmp(buf, "AB", 2) == 0,
        "recv binary fragment");
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 && read == 2 &&
            type == kBinaryMessage && memcmp(buf, "CD", 2) == 0,
        "recv continuation completes binary message");

  // Small caller buffer: message delivered across calls, nothing dropped.
  char small[4];
  CHECK(pWsReceive(ws, small, 4, &read, &type) == 1 && read == 4 &&
            type == kUtf8Fragment && memcmp(small, "0123", 4) == 0,
        "small buffer slice 1 fragment");
  CHECK(pWsReceive(ws, small, 4, &read, &type) == 1 && read == 4 &&
            type == kUtf8Fragment && memcmp(small, "4567", 4) == 0,
        "small buffer slice 2 fragment");
  CHECK(pWsReceive(ws, small, 4, &read, &type) == 1 && read == 2 &&
            type == kUtf8Message && memcmp(small, "89", 2) == 0,
        "small buffer slice 3 message");

  // Server ping surfaces; caller answers with pong.
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 && read == 2 &&
            type == kPing && memcmp(buf, "p1", 2) == 0,
        "recv ping");
  CHECK(pWsSend(ws, kPong, (void*)"p1", 2) == 1, "send pong");
  // Client ping, server pong.
  CHECK(pWsSend(ws, kPing, (void*)"cp", 2) == 1, "send ping");
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 && read == 2 &&
            type == kPong && memcmp(buf, "cp", 2) == 0,
        "recv pong");

  // Send validation: oversized control payload, fragment opcode mismatch.
  char oversized[126];
  memset(oversized, 'x', sizeof(oversized));
  CHECK(pWsSend(ws, kPing, oversized, sizeof(oversized)) == 0 &&
            pGetLastError() == 87,
        "ping 126 bytes rejected");
  CHECK(pWsSend(ws, kUtf8Fragment, (void*)"x", 1) == 1, "open utf8 frag");
  CHECK(pWsSend(ws, kBinaryMessage, (void*)"y", 1) == 0 &&
            pGetLastError() == 87,
        "binary piece in utf8 fragment rejected");
  CHECK(pWsSend(ws, kUtf8Message, (void*)"z", 1) == 1, "close utf8 frag");
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 && read == 2 &&
            type == kUtf8Message && memcmp(buf, "xz", 2) == 0,
        "echo xz");

  // Reserved close code rejected by Shutdown.
  CHECK(pWsShutdown(ws, 1005, nullptr, 0) == 0 && pGetLastError() == 87,
        "Shutdown reserved code 1005 rejected");

  // Close handshake: peer replies with its own code/reason.
  CHECK(pWsClose(ws, 1000, "done", 4) == 1, "Close");
  memset(reason, 0, sizeof(reason));
  CHECK(pWsQueryClose(ws, &code, reason, sizeof(reason), &consumed) == 1 &&
            code == 1000 && consumed == 8 &&
            memcmp(reason, "peer-bye", 8) == 0,
        "QueryCloseStatus peer code/reason bytes");
  char tiny[4];
  CHECK(pWsQueryClose(ws, &code, tiny, sizeof(tiny), &consumed) == 0 &&
            pGetLastError() == 122 && consumed == 8,
        "QueryCloseStatus small buffer 122 + needed");
  CHECK(pWsClose(ws, 1000, nullptr, 0) == 0 && pGetLastError() == 12019,
        "second Close fails 12019");
  CHECK(pWsSend(ws, kUtf8Message, (void*)"late", 4) == 0,
        "send after close fails");

  close_all(ws, req, connect, session);
  fixture_join(&f);
  CHECK(f.st.req_has_upgrade_headers, "server saw upgrade headers");
  CHECK(f.st.req_has_key, "server saw Sec-WebSocket-Key");
  CHECK(f.st.all_client_frames_masked, "all client frames masked");
  CHECK(f.st.saw_pong_p1, "server saw pong p1");
  CHECK(f.st.close_code_seen == 1000 &&
            strcmp(f.st.close_reason_seen, "done") == 0,
        "server saw close 1000/done");
  CHECK(f.st.saw_eof_after_close, "transport closed after handshake");
}

static void test_bad_handshakes() {
  printf("[bad handshakes]\n");
  // Wrong Sec-WebSocket-Accept -> CompleteUpgrade refuses.
  {
    fixture f;
    CHECK(fixture_start(&f, 1), "fixture bad-accept");
    void *session, *connect;
    void* req = make_request(f.port, "/bad", 0, 1, &session, &connect);
    CHECK(req && pSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) == 1,
          "bad-accept SendRequest");
    CHECK(pReceiveResponse(req, nullptr) == 1, "bad-accept ReceiveResponse");
    CHECK(pCompleteUpgrade(req, 0) == nullptr && pGetLastError() == 12152,
          "bad accept refused 12152");
    close_all(nullptr, req, connect, session);
    fixture_join(&f);
  }
  // Server answers 200 instead of upgrading.
  {
    fixture f;
    CHECK(fixture_start(&f, 2), "fixture http-200");
    void *session, *connect;
    void* req = make_request(f.port, "/plain", 0, 1, &session, &connect);
    CHECK(req && pSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) == 1,
          "200 SendRequest");
    CHECK(pReceiveResponse(req, nullptr) == 1, "200 ReceiveResponse");
    CHECK(pCompleteUpgrade(req, 0) == nullptr && pGetLastError() == 12152,
          "non-101 refused 12152");
    close_all(nullptr, req, connect, session);
    fixture_join(&f);
  }
  // No upgrade option set: even a 101 cannot complete; setting the
  // option after send also fails.
  {
    fixture f;
    CHECK(fixture_start(&f, 3), "fixture no-option");
    void *session, *connect;
    void* req = make_request(f.port, "/manual", 0, 0, &session, &connect);
    CHECK(req && pSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) == 1,
          "no-option SendRequest");
    CHECK(pSetOption(req, kOptUpgrade, nullptr, 0) == 0 &&
              pGetLastError() == 12019,
          "SetOption upgrade after send fails 12019");
    CHECK(pReceiveResponse(req, nullptr) == 1, "no-option ReceiveResponse");
    CHECK(pCompleteUpgrade(req, 0) == nullptr && pGetLastError() == 12019,
          "CompleteUpgrade without option fails 12019");
    close_all(nullptr, req, connect, session);
    fixture_join(&f);
    CHECK(!f.st.req_has_key, "no key sent without upgrade option");
  }
  // wss:// upgrade is a named fail before any connection attempt.
  {
    void *session, *connect;
    void* req = make_request(443, "/secure", 0x00800000u /*FLAG_SECURE*/, 1,
                             &session, &connect);
    CHECK(req && pSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) == 0 &&
              pGetLastError() == 50,
          "wss upgrade named fail 50");
    close_all(nullptr, req, connect, session);
  }
}

static void test_masked_server() {
  printf("[masked server frame]\n");
  fixture f;
  CHECK(fixture_start(&f, 4), "fixture masked");
  void *session, *connect, *req;
  void* ws = upgrade(f.port, "/masked", &session, &connect, &req);
  if (!ws) { fixture_join(&f); return; }
  char buf[64];
  u32 read = 0, type = 99;
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 0 &&
            pGetLastError() == 12152,
        "masked server frame rejected 12152");
  close_all(ws, req, connect, session);
  fixture_join(&f);
  CHECK(f.st.close_code_seen == 1002,
        "client failed connection with close 1002");
}

static void test_server_close_first() {
  printf("[server close first]\n");
  fixture f;
  CHECK(fixture_start(&f, 5), "fixture server-close");
  void *session, *connect, *req;
  void* ws = upgrade(f.port, "/close-first", &session, &connect, &req);
  if (!ws) { fixture_join(&f); return; }
  char buf[64];
  u32 read = 0, type = 99;
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 &&
            type == kClose && read == 12 &&
            (((unsigned char)buf[0] << 8) | (unsigned char)buf[1]) == 1011,
        "recv close frame 1011");
  u16 code = 0;
  char reason[64] = {0};
  u32 consumed = 0;
  CHECK(pWsQueryClose(ws, &code, reason, sizeof(reason), &consumed) == 1 &&
            code == 1011 && consumed == 10 &&
            memcmp(reason, "going away", 10) == 0,
        "QueryCloseStatus 1011/going away");
  CHECK(pWsSend(ws, kUtf8Message, (void*)"late", 4) == 0,
        "send after peer close fails");
  CHECK(pWsClose(ws, 1000, "ack", 3) == 1, "Close echoes and finishes");
  close_all(ws, req, connect, session);
  fixture_join(&f);
  CHECK(f.st.close_code_seen == 1000 &&
            strcmp(f.st.close_reason_seen, "ack") == 0,
        "server saw close echo 1000/ack");
  CHECK(f.st.saw_eof_after_close, "transport closed");
}

static void test_shutdown() {
  printf("[shutdown]\n");
  fixture f;
  CHECK(fixture_start(&f, 6), "fixture shutdown");
  void *session, *connect, *req;
  void* ws = upgrade(f.port, "/shutdown", &session, &connect, &req);
  if (!ws) { fixture_join(&f); return; }
  CHECK(pWsShutdown(ws, 1001, "leaving", 7) == 1, "Shutdown");
  CHECK(pWsSend(ws, kUtf8Message, (void*)"late", 4) == 0 &&
            pGetLastError() == 12019,
        "send after shutdown fails 12019");
  CHECK(pWsShutdown(ws, 1001, nullptr, 0) == 0, "second Shutdown fails");
  char buf[64];
  u32 read = 0, type = 99;
  CHECK(pWsReceive(ws, buf, sizeof(buf), &read, &type) == 1 &&
            type == kClose && read == 5,
        "recv peer close after shutdown");
  u16 code = 0;
  char reason[64] = {0};
  u32 consumed = 0;
  CHECK(pWsQueryClose(ws, &code, reason, sizeof(reason), &consumed) == 1 &&
            code == 1001 && consumed == 3 && memcmp(reason, "ack", 3) == 0,
        "QueryCloseStatus 1001/ack");
  CHECK(pWsClose(ws, 1000, nullptr, 0) == 1,
        "Close after shutdown completes");
  close_all(ws, req, connect, session);
  fixture_join(&f);
  CHECK(f.st.close_code_seen == 1001 &&
            strcmp(f.st.close_reason_seen, "leaving") == 0,
        "server saw shutdown close 1001/leaving");
  CHECK(f.st.saw_eof_after_close, "no second close frame, transport closed");
}

int main() {
  alarm(60);
  signal(SIGPIPE, SIG_IGN);  // fixture sends to possibly-closed peers
  setvbuf(stdout, nullptr, _IOLBF, 0);
  // Anchor the server SHA-1/accept to the RFC 6455 section 1.3 example.
  char accept_val[64];
  srv_accept("dGhlIHNhbXBsZSBub25jZQ==", accept_val);
  CHECK(strcmp(accept_val, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0,
        "RFC 6455 accept vector");

  trt_bridge_boot(nullptr);
  trt_bridge_register_kernel32();
  trt_bridge_register_winhttp();

  pOpen = sym<OpenFn>("winhttp.dll", "WinHttpOpen");
  pConnect = sym<ConnectFn>("winhttp.dll", "WinHttpConnect");
  pOpenRequest = sym<OpenRequestFn>("winhttp.dll", "WinHttpOpenRequest");
  pSetOption = sym<SetOptionFn>("winhttp.dll", "WinHttpSetOption");
  pSendRequest = sym<SendRequestFn>("winhttp.dll", "WinHttpSendRequest");
  pReceiveResponse =
      sym<ReceiveResponseFn>("winhttp.dll", "WinHttpReceiveResponse");
  pQueryHeaders = sym<QueryHeadersFn>("winhttp.dll", "WinHttpQueryHeaders");
  pCloseHandle = sym<CloseHandleFn>("winhttp.dll", "WinHttpCloseHandle");
  pCompleteUpgrade =
      sym<CompleteUpgradeFn>("winhttp.dll", "WinHttpWebSocketCompleteUpgrade");
  pWsSend = sym<WsSendFn>("winhttp.dll", "WinHttpWebSocketSend");
  pWsReceive = sym<WsReceiveFn>("winhttp.dll", "WinHttpWebSocketReceive");
  pWsClose = sym<WsCloseFn>("winhttp.dll", "WinHttpWebSocketClose");
  pWsShutdown = sym<WsCloseFn>("winhttp.dll", "WinHttpWebSocketShutdown");
  pWsQueryClose =
      sym<WsQueryCloseFn>("winhttp.dll", "WinHttpWebSocketQueryCloseStatus");
  pGetLastError = sym<GetLastErrorFn>("kernel32.dll", "GetLastError");
  CHECK(pOpen && pConnect && pOpenRequest && pSetOption && pSendRequest &&
            pReceiveResponse && pQueryHeaders && pCloseHandle &&
            pCompleteUpgrade && pWsSend && pWsReceive && pWsClose &&
            pWsShutdown && pWsQueryClose && pGetLastError,
        "all symbols resolved");
  if (g_fail) {
    printf("test_winhttp_websocket: %d passed, %d failed\n", g_pass, g_fail);
    return 1;
  }

  test_echo();
  test_bad_handshakes();
  test_masked_server();
  test_server_close_first();
  test_shutdown();

  printf("test_winhttp_websocket: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
