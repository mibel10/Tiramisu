// tiramisu/tests/test_urlmon.cpp
// R7 urlmon slice 1: URLDownloadToFile/CacheFile, URLOpenBlockingStream,
// IBindStatusCallback progress, file:// via VFS, FindMimeFromData,
// CoInternet* utilities, security/zone managers, session options.
// Transport is exercised against a loopback mock HTTP server only —
// no external network. HTTPS is asserted to fail honestly (never a
// silent downgrade, never fake success) against a plain-HTTP endpoint.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_urlmon.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <signal.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_ole(void);
void trt_vfs_mount(const char* drive_prefix, const char* host_path);
}

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (cond) {                                                                \
      ++g_pass;                                                                \
    } else {                                                                   \
      ++g_fail;                                                                \
      printf("  FAIL: %s (line %d)\n", msg, __LINE__);                         \
    }                                                                          \
  } while (0)

template <typename Fn>
static Fn sym(const char* name) {
  void* p = trt_resolve_export("urlmon.dll", name, 0);
  if (!p) printf("  MISSING SYMBOL: urlmon.dll!%s\n", name);
  return reinterpret_cast<Fn>(p);
}
static void a2w(const char* s, u16* out, size_t cap) {
  size_t i = 0;
  for (; s[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)s[i];
  out[i] = 0;
}
static bool w_eq(const u16* w, const char* a) {
  size_t i = 0;
  while (w[i] && a[i]) {
    if (w[i] != (u16)(u8)a[i]) return false;
    ++i;
  }
  return w[i] == 0 && a[i] == 0;
}

// ---- mock HTTP server (loopback, one request per connection) ----
static const char kBody[] = "hello urlmon world, this is the payload";
static int g_listen_fd = -1;
static int g_port = 0;

static void* server_thread(void*) {
  for (;;) {
    int c = accept(g_listen_fd, nullptr, nullptr);
    if (c < 0) return nullptr;
    char req[4096];
    ssize_t n = recv(c, req, sizeof(req) - 1, 0);
    if (n <= 0) {
      close(c);
      continue;
    }
    req[n] = 0;
    char resp[8192];
    int len;
    if (strstr(req, "GET /payload.txt")) {
      len = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     strlen(kBody), kBody);
    } else if (strstr(req, "GET /redir")) {
      len = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 302 Found\r\nLocation: /payload.txt\r\n"
                     "Content-Length: 0\r\nConnection: close\r\n\r\n");
    } else if (strstr(req, "GET /chunked")) {
      len = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                     "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                     "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n");
    } else if (strstr(req, "GET /drip")) {
      // 30 bytes in three 10-byte chunks, 250ms apart: async tests use
      // this to observe in-flight state, E_PENDING, abort, suspend.
      len = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                     "Content-Length: 30\r\nConnection: close\r\n\r\n");
      send(c, resp, len, MSG_NOSIGNAL);
      send(c, "0123456789", 10, MSG_NOSIGNAL);
      usleep(250000);
      send(c, "ABCDEFGHIJ", 10, MSG_NOSIGNAL);
      usleep(250000);
      send(c, "0123456789", 10, MSG_NOSIGNAL);
      close(c);
      continue;
    } else if (strstr(req, "GET /big")) {
      // 200000 bytes of 'x' with content-length (progress in chunks).
      len = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                     "Content-Length: 200000\r\nConnection: close\r\n\r\n");
      send(c, resp, len, 0);
      char block[8192];
      memset(block, 'x', sizeof(block));
      int left = 200000;
      while (left > 0) {
        int chunk = left > (int)sizeof(block) ? (int)sizeof(block) : left;
        if (send(c, block, chunk, 0) <= 0) break;
        left -= chunk;
      }
      close(c);
      continue;
    } else {
      len = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n"
                     "Connection: close\r\n\r\nnope");
    }
    send(c, resp, len, 0);
    close(c);
  }
}

static bool start_server() {
  g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (g_listen_fd < 0) return false;
  int one = 1;
  setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(g_listen_fd, (sockaddr*)&addr, sizeof(addr)) != 0) return false;
  socklen_t alen = sizeof(addr);
  getsockname(g_listen_fd, (sockaddr*)&addr, &alen);
  g_port = ntohs(addr.sin_port);
  if (listen(g_listen_fd, 8) != 0) return false;
  pthread_t th;
  return pthread_create(&th, nullptr, server_thread, nullptr) == 0;
}

// ---- recording IBindStatusCallback ----
struct rec_cb {
  void** vtbl;
  u32 ref;
  int started, stopped;
  i32 stop_hr;
  u32 last_progress, last_max, last_status;
  int saw_begin, saw_downloading, saw_end, saw_mime, saw_cache_name;
  int abort_on_progress;
  // async binding recording (written from the download worker thread)
  pthread_mutex_t mu;
  u32 bindf;
  int bindf_set;
  void* binding;      // addref'd in OnStartBinding
  int data_calls;
  u32 data_bscf[16];
  u32 data_size[16];
  void* data_stream;  // addref'd from first OnDataAvailable
  int object_calls;
  void* object_ptr;   // addref'd in OnObjectAvailable
  char seq[256];
  int seq_len;
};
static void rec_seq(rec_cb* r, char c) {
  pthread_mutex_lock(&r->mu);
  if (r->seq_len + 1 < (int)sizeof(r->seq)) {
    r->seq[r->seq_len++] = c;
    r->seq[r->seq_len] = 0;
  }
  pthread_mutex_unlock(&r->mu);
}
static void rec_addref_obj(void* o) {
  if (o) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)o)[1])(o);
}
static i32 TRT_GUEST_ABI rec_qi(void*, const void*, void** out) {
  if (out) *out = nullptr;
  return (i32)0x80004002u;
}
static u32 TRT_GUEST_ABI rec_addref(void* s) { return ++((rec_cb*)s)->ref; }
static u32 TRT_GUEST_ABI rec_release(void* s) { return --((rec_cb*)s)->ref; }
static i32 TRT_GUEST_ABI rec_start(void* s, u32, void* binding) {
  auto* r = (rec_cb*)s;
  r->started++;
  CHECK(binding != nullptr, "OnStartBinding gets an IBinding");
  if (binding && !r->binding) {
    r->binding = binding;
    rec_addref_obj(binding);
  }
  rec_seq(r, 'S');
  return 0;
}
static i32 TRT_GUEST_ABI rec_progress(void* s, u32 done, u32 max, u32 status,
                                      const u16*) {
  auto* r = (rec_cb*)s;
  r->last_progress = done;
  r->last_max = max;
  r->last_status = status;
  if (status == 4) r->saw_begin = 1;
  if (status == 5) r->saw_downloading = 1;
  if (status == 6) r->saw_end = 1;
  if (status == 13) r->saw_mime = 1;
  if (status == 14) r->saw_cache_name = 1;
  if (r->abort_on_progress && status == 5) return (i32)0x80004004u;
  return 0;
}
static i32 TRT_GUEST_ABI rec_stop(void* s, i32 hr, const u16*) {
  auto* r = (rec_cb*)s;
  rec_seq(r, 'T');
  pthread_mutex_lock(&r->mu);
  r->stopped++;
  r->stop_hr = hr;
  pthread_mutex_unlock(&r->mu);
  return 0;
}
static i32 TRT_GUEST_ABI rec_notimpl(void*) { return (i32)0x80004001u; }
static i32 TRT_GUEST_ABI rec_get_bind_info(void* s, u32* bindf, void* info) {
  auto* r = (rec_cb*)s;
  if (!r->bindf_set) return (i32)0x80004001u;
  *bindf = r->bindf;
  // BINDINFO.cbSize must be honoured: report the size we were given.
  u32 cb_size = *(u32*)info;
  CHECK(cb_size >= 76, "GetBindInfo receives a sized BINDINFO");
  return 0;
}
struct rec_stgmedium {
  u32 tymed;
  void* pstm;
  void* punk;
};
static i32 TRT_GUEST_ABI rec_data(void* s, u32 bscf, u32 size, void* fmt,
                                  void* med) {
  auto* r = (rec_cb*)s;
  rec_seq(r, 'D');
  pthread_mutex_lock(&r->mu);
  if (r->data_calls < 16) {
    r->data_bscf[r->data_calls] = bscf;
    r->data_size[r->data_calls] = size;
  }
  r->data_calls++;
  auto* m = (rec_stgmedium*)med;
  CHECK(m && m->tymed == 4 && m->pstm,
        "OnDataAvailable STGMEDIUM is TYMED_ISTREAM with a stream");
  CHECK(fmt && *(u32*)((u8*)fmt + 24) == 4,
        "OnDataAvailable FORMATETC tymed is TYMED_ISTREAM");
  if (m && m->pstm && !r->data_stream) {
    r->data_stream = m->pstm;
    rec_addref_obj(m->pstm);
  }
  pthread_mutex_unlock(&r->mu);
  return 0;
}
static i32 TRT_GUEST_ABI rec_object(void* s, const void*, void* obj) {
  auto* r = (rec_cb*)s;
  rec_seq(r, 'O');
  pthread_mutex_lock(&r->mu);
  r->object_calls++;
  if (obj && !r->object_ptr) {
    r->object_ptr = obj;
    rec_addref_obj(obj);
  }
  pthread_mutex_unlock(&r->mu);
  return 0;
}
static void* g_rec_vtbl[11] = {
    (void*)&rec_qi,      (void*)&rec_addref,  (void*)&rec_release,
    (void*)&rec_start,   (void*)&rec_notimpl, (void*)&rec_notimpl,
    (void*)&rec_progress, (void*)&rec_stop,   (void*)&rec_get_bind_info,
    (void*)&rec_data,    (void*)&rec_object,
};
static rec_cb make_cb() {
  rec_cb r{};
  r.vtbl = g_rec_vtbl;
  r.ref = 1;
  pthread_mutex_init(&r.mu, nullptr);
  return r;
}
static bool wait_stopped(rec_cb* r, int timeout_ms) {
  for (int waited = 0; waited < timeout_ms; waited += 10) {
    pthread_mutex_lock(&r->mu);
    int done = r->stopped > 0;
    pthread_mutex_unlock(&r->mu);
    if (done) return true;
    usleep(10000);
  }
  return false;
}
static bool wait_data(rec_cb* r, int at_least, int timeout_ms) {
  for (int waited = 0; waited < timeout_ms; waited += 10) {
    pthread_mutex_lock(&r->mu);
    int n = r->data_calls;
    pthread_mutex_unlock(&r->mu);
    if (n >= at_least) return true;
    usleep(10000);
  }
  return false;
}
// Fake IStream for IPersistStream Save/Load round-trip.
struct fake_stream {
  void** vtbl;
  u32 ref;
  u8 buf[8192];
  u64 len, pos;
};
static i32 TRT_GUEST_ABI fake_qi(void*, const void*, void** out) {
  if (out) *out = nullptr;
  return (i32)0x80004002u;
}
static u32 TRT_GUEST_ABI fake_addref(void* s) { return ++((fake_stream*)s)->ref; }
static u32 TRT_GUEST_ABI fake_release(void* s) { return --((fake_stream*)s)->ref; }
static i32 TRT_GUEST_ABI fake_read(void* s, void* out, u32 n, u32* got) {
  auto* f = (fake_stream*)s;
  u64 avail = f->len > f->pos ? f->len - f->pos : 0;
  u32 g = (u32)(avail < n ? avail : n);
  memcpy(out, f->buf + f->pos, g);
  f->pos += g;
  if (got) *got = g;
  return g == n ? 0 : 1;
}
static i32 TRT_GUEST_ABI fake_write(void* s, const void* in, u32 n, u32* w) {
  auto* f = (fake_stream*)s;
  memcpy(f->buf + f->pos, in, n);
  f->pos += n;
  if (f->pos > f->len) f->len = f->pos;
  if (w) *w = n;
  return 0;
}
static i32 TRT_GUEST_ABI fake_notimpl(void*) { return (i32)0x80004001u; }
static void* g_fake_vtbl[14] = {
    (void*)&fake_qi,    (void*)&fake_addref, (void*)&fake_release,
    (void*)&fake_read,  (void*)&fake_write,  (void*)&fake_notimpl,
    (void*)&fake_notimpl, (void*)&fake_notimpl, (void*)&fake_notimpl,
    (void*)&fake_notimpl, (void*)&fake_notimpl, (void*)&fake_notimpl,
    (void*)&fake_notimpl, (void*)&fake_notimpl,
};

using DlFileA = i32(TRT_GUEST_ABI*)(void*, const char*, const char*, u32, void*);
using DlFileW = i32(TRT_GUEST_ABI*)(void*, const u16*, const u16*, u32, void*);
using DlCacheA = i32(TRT_GUEST_ABI*)(void*, const char*, char*, u32, u32, void*);
using OpenStreamA = i32(TRT_GUEST_ABI*)(void*, const char*, void**, u32, void*);
using FindMime = i32(TRT_GUEST_ABI*)(void*, const u16*, const void*, u32,
                                     const u16*, u32, u16**, u32);

static bool read_host_file(const char* path, char* out, size_t cap) {
  FILE* f = fopen(path, "rb");
  if (!f) return false;
  size_t n = fread(out, 1, cap - 1, f);
  out[n] = 0;
  fclose(f);
  return true;
}

int main() {
  signal(SIGPIPE, SIG_IGN);  // abort tests close sockets mid-send
  trt_bridge_boot(nullptr);
  trt_bridge_register_kernel32();
  trt_bridge_register_ole();
  trt_bridge_register_urlmon();

  char drive[128];
  snprintf(drive, sizeof(drive), "/tmp/urlmon-test-%d", (int)getpid());
  char cmd[256];
  snprintf(cmd, sizeof(cmd), "mkdir -p %s", drive);
  if (system(cmd) != 0) printf("  (mkdir scratch failed)\n");
  trt_vfs_mount("c:", drive);

  CHECK(start_server(), "mock server starts");
  char base[128];
  snprintf(base, sizeof(base), "http://127.0.0.1:%d", g_port);

  auto dl_file_a = sym<DlFileA>("URLDownloadToFileA");
  auto dl_file_w = sym<DlFileW>("URLDownloadToFileW");
  auto dl_cache_a = sym<DlCacheA>("URLDownloadToCacheFileA");
  auto open_stream = sym<OpenStreamA>("URLOpenBlockingStreamA");
  CHECK(dl_file_a && dl_file_w && dl_cache_a && open_stream,
        "download exports resolve");

  // 1. Plain HTTP download to file with progress callbacks.
  {
    char url[256];
    snprintf(url, sizeof(url), "%s/payload.txt", base);
    rec_cb cb = make_cb();
    i32 hr = dl_file_a(nullptr, url, "C:\\dl\\payload.txt", 0, &cb);
    CHECK(hr == 0, "URLDownloadToFileA http 200 -> S_OK");
    char host[256], content[256];
    snprintf(host, sizeof(host), "%s/dl/payload.txt", drive);
    CHECK(read_host_file(host, content, sizeof(content)) &&
              strcmp(content, kBody) == 0,
          "downloaded file has exact bytes");
    CHECK(cb.started == 1 && cb.stopped == 1 && cb.stop_hr == 0,
          "OnStartBinding/OnStopBinding fired once, S_OK");
    CHECK(cb.saw_begin && cb.saw_downloading && cb.saw_end && cb.saw_mime,
          "OnProgress begin/downloading/end/mime fired");
    CHECK(cb.last_progress == strlen(kBody) &&
              cb.last_max == strlen(kBody),
          "final OnProgress counts are real byte counts");
  }
  // 2. Wide variant + redirect following.
  {
    char url[256];
    snprintf(url, sizeof(url), "%s/redir", base);
    u16 wurl[256], wfile[128];
    a2w(url, wurl, 256);
    a2w("C:\\dl\\redir.txt", wfile, 128);
    i32 hr = dl_file_w(nullptr, wurl, wfile, 0, nullptr);
    char host[256], content[256];
    snprintf(host, sizeof(host), "%s/dl/redir.txt", drive);
    CHECK(hr == 0 && read_host_file(host, content, sizeof(content)) &&
              strcmp(content, kBody) == 0,
          "URLDownloadToFileW follows redirect to real bytes");
  }
  // 3. Chunked body via blocking stream + IStream read/seek/stat.
  {
    char url[256];
    snprintf(url, sizeof(url), "%s/chunked", base);
    void* stream = nullptr;
    i32 hr = open_stream(nullptr, url, &stream, 0, nullptr);
    CHECK(hr == 0 && stream != nullptr, "URLOpenBlockingStreamA chunked");
    if (stream) {
      void** vtbl = *(void***)stream;
      using ReadFn = i32(TRT_GUEST_ABI*)(void*, void*, u32, u32*);
      using SeekFn = i32(TRT_GUEST_ABI*)(void*, i64, u32, u64*);
      using StatFn = i32(TRT_GUEST_ABI*)(void*, void*, u32);
      char buf[64] = {0};
      u32 got = 0;
      CHECK(((ReadFn)vtbl[3])(stream, buf, sizeof(buf) - 1, &got) == 1 &&
                got == 11 && memcmp(buf, "hello world", 11) == 0,
            "IStream::Read returns chunked body, S_FALSE at EOF");
      u64 pos = 999;
      CHECK(((SeekFn)vtbl[5])(stream, 0, 0, &pos) == 0 && pos == 0,
            "IStream::Seek to start");
      u8 statstg[72];
      CHECK(((StatFn)vtbl[12])(stream, statstg, 0) == 0, "IStream::Stat");
      u64 cb_size;
      memcpy(&cb_size, statstg + 8, 8);
      CHECK(cb_size == 11, "STATSTG.cbSize is the real size");
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(stream);
    }
  }
  // 4. 404 -> INET_E_RESOURCE_NOT_FOUND, no file left behind.
  {
    char url[256];
    snprintf(url, sizeof(url), "%s/missing", base);
    rec_cb cb = make_cb();
    i32 hr = dl_file_a(nullptr, url, "C:\\dl\\missing.txt", 0, &cb);
    CHECK(hr == (i32)0x800C0005u, "404 -> INET_E_RESOURCE_NOT_FOUND");
    char host[256];
    snprintf(host, sizeof(host), "%s/dl/missing.txt", drive);
    CHECK(access(host, F_OK) != 0, "error body is not saved as the file");
    CHECK(cb.stopped == 1 && cb.stop_hr == hr,
          "OnStopBinding carries the failure HRESULT");
  }
  // 5. https against a plain-HTTP endpoint: honest failure, no downgrade,
  //    no file. (On the Linux harness there is no TLS stack at all:
  //    INET_E_SECURITY_PROBLEM; on a TLS-capable host the handshake fails
  //    the same way. Either way it must not succeed over plain HTTP.)
  {
    char url[256];
    snprintf(url, sizeof(url), "https://127.0.0.1:%d/payload.txt", g_port);
    i32 hr = dl_file_a(nullptr, url, "C:\\dl\\https.txt", 0, nullptr);
    CHECK(hr != 0, "https to plain endpoint fails, never downgrades");
    char host[256];
    snprintf(host, sizeof(host), "%s/dl/https.txt", drive);
    CHECK(access(host, F_OK) != 0, "failed https leaves no file");
    printf("  https failure HRESULT: 0x%08X\n", (u32)hr);
  }
  // 6. Unknown scheme + invalid URL named failures.
  {
    i32 hr = dl_file_a(nullptr, "ftp://127.0.0.1/x", "C:\\dl\\f.bin", 0,
                       nullptr);
    CHECK(hr == (i32)0x800C000Du, "ftp -> INET_E_UNKNOWN_PROTOCOL");
    hr = dl_file_a(nullptr, "not a url", "C:\\dl\\f.bin", 0, nullptr);
    CHECK(hr == (i32)0x800C0002u, "schemeless -> INET_E_INVALID_URL");
    hr = dl_file_a(nullptr, nullptr, "C:\\dl\\f.bin", 0, nullptr);
    CHECK(hr == (i32)0x80070057u, "NULL url -> E_INVALIDARG");
  }
  // 7. file:// through the VFS (source planted in the scratch drive).
  {
    char host[256];
    snprintf(host, sizeof(host), "%s/source.txt", drive);
    FILE* f = fopen(host, "wb");
    fputs("from the vfs", f);
    fclose(f);
    rec_cb cb = make_cb();
    i32 hr = dl_file_a(nullptr, "file:///C:/source.txt", "C:\\dl\\copy.txt",
                       0, &cb);
    char out_host[256], content[128];
    snprintf(out_host, sizeof(out_host), "%s/dl/copy.txt", drive);
    CHECK(hr == 0 && read_host_file(out_host, content, sizeof(content)) &&
              strcmp(content, "from the vfs") == 0,
          "file:///C:/ download copies VFS bytes");
    CHECK(cb.last_max == 12 && cb.last_progress == 12,
          "file:// progress counts are real");
    hr = dl_file_a(nullptr, "file:///C:/nope.txt", "C:\\dl\\nope.txt", 0,
                   nullptr);
    CHECK(hr == (i32)0x800C0005u, "missing file:// -> RESOURCE_NOT_FOUND");
    hr = dl_file_a(nullptr, "file://otherhost/share/x", "C:\\dl\\x", 0,
                   nullptr);
    CHECK(hr == (i32)0x800C0004u, "remote file host -> CANNOT_CONNECT");
  }
  // 8. Cache file: real path returned, real bytes, cache-name callback.
  {
    char url[256], buf[512] = {0};
    snprintf(url, sizeof(url), "%s/payload.txt", base);
    rec_cb cb = make_cb();
    i32 hr = dl_cache_a(nullptr, url, buf, sizeof(buf), 0, &cb);
    CHECK(hr == 0 && strstr(buf, "INetCache") && strstr(buf, ".txt"),
          "URLDownloadToCacheFileA returns INetCache guest path");
    CHECK(cb.saw_cache_name, "CACHEFILENAMEAVAILABLE fired");
    // The returned guest path must open through file://.
    char file_url[600];
    snprintf(file_url, sizeof(file_url), "file:///%s", buf);
    for (char* p = file_url; *p; ++p)
      if (*p == '\\') *p = '/';
    void* stream = nullptr;
    hr = open_stream(nullptr, file_url, &stream, 0, nullptr);
    CHECK(hr == 0 && stream != nullptr, "cache file reopens via file://");
    if (stream) {
      void** vtbl = *(void***)stream;
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(stream);
    }
    char tiny[8];
    hr = dl_cache_a(nullptr, url, tiny, sizeof(tiny), 0, nullptr);
    CHECK(hr == (i32)0x8007007Au, "tiny cache buffer -> INSUFFICIENT_BUFFER");
  }
  // 9. Callback abort mid-download (big body, abort on first progress).
  {
    char url[256];
    snprintf(url, sizeof(url), "%s/big", base);
    rec_cb cb = make_cb();
    cb.abort_on_progress = 1;
    i32 hr = dl_file_a(nullptr, url, "C:\\dl\\big.bin", 0, &cb);
    CHECK(hr == (i32)0x80004004u, "OnProgress E_ABORT aborts download");
    char host[256];
    snprintf(host, sizeof(host), "%s/dl/big.bin", drive);
    CHECK(access(host, F_OK) != 0, "aborted partial file removed");
  }
  // 10. FindMimeFromData sniffing.
  {
    auto find_mime = sym<FindMime>("FindMimeFromData");
    CHECK(find_mime != nullptr, "FindMimeFromData resolves");
    struct {
      const u8* data;
      u32 size;
      const char* want;
    } cases[] = {
        {(const u8*)"\x89PNG\r\n\x1a\n....", 12, "image/png"},
        {(const u8*)"\xFF\xD8\xFF\xE0....", 8, "image/jpeg"},
        {(const u8*)"GIF89a....", 10, "image/gif"},
        {(const u8*)"BM....", 14, "image/bmp"},
        {(const u8*)"<html><body>x", 13, "text/html"},
        {(const u8*)"  <?xml version=\"1.0\"?>", 23, "text/xml"},
        {(const u8*)"PK\x03\x04....", 8, "application/zip"},
        {(const u8*)"MZ....", 6, "application/x-msdownload"},
        {(const u8*)"plain text here\n", 16, "text/plain"},
        {(const u8*)"{\"a\":1}", 7, "application/json"},
        {(const u8*)"\x00\x01\x02\x03", 4, "application/octet-stream"},
    };
    for (auto& c : cases) {
      u16* mime = nullptr;
      i32 hr = find_mime(nullptr, nullptr, c.data, c.size, nullptr, 0,
                         &mime, 0);
      CHECK(hr == 0 && mime && w_eq(mime, c.want), c.want);
      // Freed with CoTaskMemFree semantics: header layout matches ole32.
      if (mime) free((u64*)mime - 1);
    }
    // Binary sniff beats a wrong proposal.
    u16 proposed[64];
    a2w("text/plain", proposed, 64);
    u16* mime = nullptr;
    find_mime(nullptr, nullptr, (const u8*)"\x89PNG\r\n\x1a\n", 8, proposed,
              0, &mime, 0);
    CHECK(mime && w_eq(mime, "image/png"), "sniff beats wrong proposal");
    if (mime) free((u64*)mime - 1);
  }
  // 11. CoInternetParseUrl / CombineUrl / CompareUrl / IsValidURL / UA.
  {
    using ParseFn = i32(TRT_GUEST_ABI*)(const u16*, u32, u32, u16*, u32, u32*);
    using CombineFn = i32(TRT_GUEST_ABI*)(const u16*, const u16*, u32, u16*,
                                          u32, u32*);
    using CompareFn = i32(TRT_GUEST_ABI*)(const u16*, const u16*, u32);
    using ValidFn = i32(TRT_GUEST_ABI*)(void*, const u16*, u32);
    using UaFn = i32(TRT_GUEST_ABI*)(u32, char*, u32*);
    auto parse = sym<ParseFn>("CoInternetParseUrl");
    auto combine = sym<CombineFn>("CoInternetCombineUrl");
    auto compare = sym<CompareFn>("CoInternetCompareUrl");
    auto valid = sym<ValidFn>("IsValidURL");
    auto ua = sym<UaFn>("ObtainUserAgentString");
    u16 url[256], out[512];
    u32 needed = 0;
    a2w("http://Example.COM:80/a/b/../c?x=1#frag", url, 256);
    CHECK(parse(url, 1, 0, out, 512, &needed) == 0 &&
              w_eq(out, "http://example.com/a/c?x=1#frag"),
          "PARSE_CANONICALIZE");
    CHECK(parse(url, 12, 0, out, 512, &needed) == 0 &&
              w_eq(out, "example.com"),
          "PARSE_SERVER");
    CHECK(parse(url, 13, 0, out, 512, &needed) == 0 && w_eq(out, "http"),
          "PARSE_SCHEMA");
    CHECK(parse(url, 6, 0, out, 512, &needed) == 0 && w_eq(out, "#frag"),
          "PARSE_ANCHOR");
    CHECK(parse(url, 99, 0, out, 512, &needed) == (i32)0x80004001u,
          "unknown PARSE action -> E_NOTIMPL");
    u16 base_w[256], rel_w[128];
    a2w("http://example.com/a/b/page.html", base_w, 256);
    a2w("../other.txt", rel_w, 128);
    CHECK(combine(base_w, rel_w, 0, out, 512, &needed) == 0 &&
              w_eq(out, "http://example.com/a/other.txt"),
          "CoInternetCombineUrl relative");
    a2w("/root.txt", rel_w, 128);
    CHECK(combine(base_w, rel_w, 0, out, 512, &needed) == 0 &&
              w_eq(out, "http://example.com/root.txt"),
          "CoInternetCombineUrl root-relative");
    u16 a_w[256], b_w[256];
    a2w("HTTP://EXAMPLE.com:80/x", a_w, 256);
    a2w("http://example.com/x", b_w, 256);
    CHECK(compare(a_w, b_w, 0) == 0, "CoInternetCompareUrl equal canonical");
    a2w("http://example.com/y", b_w, 256);
    CHECK(compare(a_w, b_w, 0) == 1, "CoInternetCompareUrl different");
    CHECK(valid(nullptr, a_w, 0) == 0, "IsValidURL http");
    a2w("not a url", a_w, 256);
    CHECK(valid(nullptr, a_w, 0) == 1, "IsValidURL rejects schemeless");
    char ua_buf[128];
    u32 ua_len = sizeof(ua_buf);
    CHECK(ua(0, ua_buf, &ua_len) == 0 && strstr(ua_buf, "Tiramisu"),
          "ObtainUserAgentString honest UA");
    ua_len = 4;
    CHECK(ua(0, ua_buf, &ua_len) == (i32)0x8007000Eu && ua_len > 4,
          "ObtainUserAgentString short buffer -> E_OUTOFMEMORY + needed");
  }
  // 12. Security manager / zone manager / session.
  {
    using CreateFn = i32(TRT_GUEST_ABI*)(void*, void**, u32);
    using SessionFn = i32(TRT_GUEST_ABI*)(u32, void**, u32);
    auto create_sec = sym<CreateFn>("CoInternetCreateSecurityManager");
    auto create_zone = sym<CreateFn>("CoInternetCreateZoneManager");
    auto get_session = sym<SessionFn>("CoInternetGetSession");
    void* sec = nullptr;
    CHECK(create_sec(nullptr, &sec, 0) == 0 && sec, "security manager");
    if (sec) {
      void** vtbl = *(void***)sec;
      using MapZoneFn = i32(TRT_GUEST_ABI*)(void*, const u16*, u32*, u32);
      using ProcessFn = i32(TRT_GUEST_ABI*)(void*, const u16*, u32, u8*, u32,
                                            u8*, u32, u32, u32);
      u16 url[256];
      u32 zone = 99;
      a2w("https://example.com/x", url, 256);
      CHECK(((MapZoneFn)vtbl[5])(sec, url, &zone, 0) == 0 && zone == 3,
            "MapUrlToZone https -> Internet");
      a2w("file:///C:/x", url, 256);
      CHECK(((MapZoneFn)vtbl[5])(sec, url, &zone, 0) == 0 && zone == 0,
            "MapUrlToZone file -> Local Machine");
      a2w("http://127.0.0.1/x", url, 256);
      CHECK(((MapZoneFn)vtbl[5])(sec, url, &zone, 0) == 0 && zone == 1,
            "MapUrlToZone loopback -> Intranet");
      u32 policy = 99;
      a2w("https://example.com/x", url, 256);
      CHECK(((ProcessFn)vtbl[7])(sec, url, 0x1002, (u8*)&policy, 4, nullptr,
                                 0, 0, 0) == 0 &&
                policy == 3,
            "ProcessUrlAction unsigned ActiveX in Internet -> DISALLOW");
      CHECK(((ProcessFn)vtbl[7])(sec, url, 0x1400, (u8*)&policy, 4, nullptr,
                                 0, 0, 0) == 0 &&
                policy == 0,
            "ProcessUrlAction script in Internet -> ALLOW");
      CHECK(((ProcessFn)vtbl[7])(sec, url, 0x9999, (u8*)&policy, 4, nullptr,
                                 0, 0, 0) == 0 &&
                policy == 1,
            "ProcessUrlAction unknown action -> QUERY (never allow)");
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(sec);
    }
    void* zm = nullptr;
    CHECK(create_zone(nullptr, &zm, 0) == 0 && zm, "zone manager");
    if (zm) {
      void** vtbl = *(void***)zm;
      using GetPolicyFn = i32(TRT_GUEST_ABI*)(void*, u32, u32, u8*, u32, u32);
      using SetPolicyFn = i32(TRT_GUEST_ABI*)(void*, u32, u32, u8*, u32, u32);
      using GetAttrsFn = i32(TRT_GUEST_ABI*)(void*, u32, u8*);
      u32 policy = 99;
      CHECK(((GetPolicyFn)vtbl[7])(zm, 3, 0x1803, (u8*)&policy, 4, 0) == 0 &&
                policy == 0,
            "GetZoneActionPolicy file download Internet -> ALLOW default");
      u32 disallow = 3;
      CHECK(((SetPolicyFn)vtbl[8])(zm, 3, 0x1803, (u8*)&disallow, 4, 0) ==
                0,
            "SetZoneActionPolicy stores override");
      CHECK(((GetPolicyFn)vtbl[7])(zm, 3, 0x1803, (u8*)&policy, 4, 0) == 0 &&
                policy == 3,
            "guest-set policy is honoured on read-back");
      u8 attrs[4 + 260 * 2 + 200 * 2 + 260 * 2 + 16];
      CHECK(((GetAttrsFn)vtbl[3])(zm, 3, attrs) == 0 &&
                w_eq((u16*)(attrs + 4), "Internet"),
            "GetZoneAttributes names the Internet zone");
      CHECK(((GetAttrsFn)vtbl[3])(zm, 9, attrs) == (i32)0x80070057u,
            "GetZoneAttributes bad zone -> E_INVALIDARG");
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(zm);
    }
    void* session = nullptr;
    CHECK(get_session(0, &session, 0) == 0 && session, "CoInternetGetSession");
    if (session) {
      void** vtbl = *(void***)session;
      using SetOptFn = i32(TRT_GUEST_ABI*)(void*, u32, void*, u32, u32);
      using GetOptFn = i32(TRT_GUEST_ABI*)(void*, u32, void*, u32*, u32);
      u32 value = 12345, got = 0, len = 4;
      CHECK(((SetOptFn)vtbl[8])(session, 42, &value, 4, 0) == 0,
            "SetSessionOption stores");
      CHECK(((GetOptFn)vtbl[9])(session, 42, &got, &len, 0) == 0 &&
                got == 12345,
            "GetSessionOption returns stored value");
      len = 4;
      CHECK(((GetOptFn)vtbl[9])(session, 43, &got, &len, 0) ==
                (i32)0x80004001u,
            "GetSessionOption unset -> E_NOTIMPL (no invented default)");
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(session);
    }
  }
  // 13. CoInternetQueryInfo truthful subset.
  {
    using QueryFn = i32(TRT_GUEST_ABI*)(const u16*, u32, u32, void*, u32,
                                        u32*, u32);
    auto query = sym<QueryFn>("CoInternetQueryInfo");
    u16 url[256];
    u32 value = 99, needed = 0;
    a2w("https://example.com/x", url, 256);
    CHECK(query(url, 13, 0, &value, 4, &needed, 0) == 0 && value == 1,
          "QUERY_IS_SECURE https");
    a2w("http://example.com/x", url, 256);
    CHECK(query(url, 13, 0, &value, 4, &needed, 0) == 0 && value == 0,
          "QUERY_IS_SECURE http is false");
    CHECK(query(url, 8, 0, &value, 4, &needed, 0) == 0 && value == 1,
          "QUERY_USES_NETWORK http");
    CHECK(query(url, 14, 0, &value, 4, &needed, 0) == (i32)0x80004001u,
          "QUERY_IS_SAFE -> E_NOTIMPL (no safety claim)");
  }

  // 14. Async moniker binding: CreateURLMoniker + RegisterBindStatusCallback
  //     + BindToStorage over file:// and loopback http (drip server).
  {
    using CreateMonikerFn = i32(TRT_GUEST_ABI*)(void*, const u16*, void**);
    using RegisterCbFn = i32(TRT_GUEST_ABI*)(void*, void*, void**, u32);
    using RevokeCbFn = i32(TRT_GUEST_ABI*)(void*, void*);
    using CreateBindCtxFn = i32(TRT_GUEST_ABI*)(u32, void**);
    using CreateAsyncBindCtxFn = i32(TRT_GUEST_ABI*)(u32, void*, void*, void**);
    auto create_moniker = sym<CreateMonikerFn>("CreateURLMoniker");
    auto create_moniker_ex =
        sym<i32(TRT_GUEST_ABI*)(void*, const u16*, void**, u32)>(
            "CreateURLMonikerEx");
    auto register_cb = sym<RegisterCbFn>("RegisterBindStatusCallback");
    auto revoke_cb = sym<RevokeCbFn>("RevokeBindStatusCallback");
    auto create_bctx = reinterpret_cast<CreateBindCtxFn>(
        trt_resolve_export("ole32.dll", "CreateBindCtx", 0));
    auto create_async_bctx = reinterpret_cast<CreateAsyncBindCtxFn>(
        trt_resolve_export("ole32.dll", "CreateAsyncBindCtx", 0));
    CHECK(create_moniker && create_moniker_ex && register_cb && revoke_cb &&
              create_bctx && create_async_bctx,
          "moniker/bindctx exports resolve");

    // Identity: display name, IsEqual, Hash, IsSystemMoniker, parse.
    {
      u16 wurl[256];
      char url[256];
      snprintf(url, sizeof(url), "%s/a/b.txt", base);
      a2w(url, wurl, 256);
      void* mon = nullptr;
      CHECK(create_moniker(nullptr, wurl, &mon) == 0 && mon,
            "CreateURLMoniker absolute");
      void** mv = *(void***)mon;
      using DisplayFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, u16**);
      u16* disp = nullptr;
      CHECK(((DisplayFn)mv[20])(mon, nullptr, nullptr, &disp) == 0 && disp &&
                w_eq(disp, url),
            "IMoniker::GetDisplayName returns the URL");
      if (disp) free((u64*)disp - 1);
      u32 mksys = 99;
      CHECK(((i32(TRT_GUEST_ABI*)(void*, u32*))mv[22])(mon, &mksys) == 0 &&
                mksys == 6,
            "IsSystemMoniker -> MKSYS_URLMONIKER (6)");
      void* mon2 = nullptr;
      CHECK(create_moniker(nullptr, wurl, &mon2) == 0 && mon2,
            "CreateURLMoniker second instance");
      CHECK(((i32(TRT_GUEST_ABI*)(void*, void*))mv[13])(mon, mon2) == 0,
            "IsEqual same URL -> S_OK");
      u32 h1 = 0, h2 = 0;
      ((i32(TRT_GUEST_ABI*)(void*, u32*))mv[14])(mon, &h1);
      ((i32(TRT_GUEST_ABI*)(void*, u32*))mv[14])(mon2, &h2);
      CHECK(h1 != 0 && h1 == h2, "Hash stable for equal monikers");
      // ParseDisplayName relative to this moniker.
      u16 wrel[64];
      a2w("../c.txt", wrel, 64);
      void* parsed = nullptr;
      u32 eaten = 0;
      using ParseFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, const u16*,
                                          u32*, void**);
      CHECK(((ParseFn)mv[21])(mon, nullptr, nullptr, wrel, &eaten,
                              &parsed) == 0 &&
                parsed && eaten == 8,
            "ParseDisplayName relative");
      if (parsed) {
        void** pv = *(void***)parsed;
        disp = nullptr;
        char want[256];
        snprintf(want, sizeof(want), "%s/c.txt", base);
        CHECK(((DisplayFn)pv[20])(parsed, nullptr, nullptr, &disp) == 0 &&
                  disp && w_eq(disp, want),
              "ParseDisplayName resolves ../ against the base URL");
        if (disp) free((u64*)disp - 1);
        ((u32(TRT_GUEST_ABI*)(void*))pv[2])(parsed);
      }
      // Relative with no context is a syntax error, named.
      void* bad = (void*)1;
      CHECK(create_moniker(nullptr, wrel, &bad) == (i32)0x800401E4u &&
                bad == nullptr,
            "relative URL without context -> MK_E_SYNTAX");
      CHECK(create_moniker_ex(nullptr, wurl, &bad, 0x40) ==
                (i32)0x80070057u,
            "CreateURLMonikerEx unknown flag -> E_INVALIDARG");
      // ComposeWith onlyIfNotGeneric -> MK_E_NEEDGENERIC.
      void* composed = nullptr;
      using ComposeFn = i32(TRT_GUEST_ABI*)(void*, void*, int, void**);
      CHECK(((ComposeFn)mv[11])(mon, mon2, 1, &composed) ==
                (i32)0x800401E2u,
            "ComposeWith(TRUE) -> MK_E_NEEDGENERIC");
      // GetClassID is a named fail (CLSID value unverified, not invented).
      u8 clsid[16];
      CHECK(((i32(TRT_GUEST_ABI*)(void*, void*))mv[3])(mon, clsid) ==
                (i32)0x80004001u,
            "GetClassID -> E_NOTIMPL (named, no invented GUID)");
      CHECK(((i32(TRT_GUEST_ABI*)(void*))mv[4])(mon) == 1,
            "IsDirty -> S_FALSE");
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon2);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }

    // Async BindToStorage over file:// with full callback sequence.
    {
      char host[256];
      snprintf(host, sizeof(host), "%s/async-src.txt", drive);
      FILE* f = fopen(host, "wb");
      fputs("async file payload 12345", f);
      fclose(f);
      u16 wurl[128];
      a2w("file:///C:/async-src.txt", wurl, 128);
      void* mon = nullptr;
      create_moniker(nullptr, wurl, &mon);
      void* bctx = nullptr;
      CHECK(create_bctx(0, &bctx) == 0 && bctx, "CreateBindCtx");
      rec_cb cb = make_cb();
      cb.bindf = 0x1 | 0x2;  // BINDF_ASYNCHRONOUS | BINDF_ASYNCSTORAGE
      cb.bindf_set = 1;
      void* prev = (void*)1;
      CHECK(register_cb(bctx, &cb, &prev, 0) == 0 && prev == nullptr,
            "RegisterBindStatusCallback, no previous");
      void* stream = nullptr;
      void** mv = *(void***)mon;
      using BindFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, const void*,
                                         void**);
      static const u8 kIidIStream[16] = {0x0C, 0x00, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
      i32 hr = ((BindFn)mv[9])(mon, bctx, nullptr, kIidIStream, &stream);
      CHECK(hr == 0x000401E8 && stream != nullptr,
            "async BindToStorage -> MK_S_ASYNCHRONOUS + stream");
      CHECK(wait_stopped(&cb, 5000), "async file bind completes");
      CHECK(cb.started == 1 && cb.stopped == 1 && cb.stop_hr == 0,
            "async file: start/stop once, S_OK");
      CHECK(cb.data_calls >= 2 && (cb.data_bscf[0] & 1) &&
                (cb.data_bscf[cb.data_calls - 1] & 4) &&
                (cb.data_bscf[cb.data_calls - 1] & 8),
            "OnDataAvailable FIRST then LAST|DATAFULLYAVAILABLE");
      CHECK(cb.data_size[cb.data_calls - 1] == 24,
            "final OnDataAvailable dwSize is the real byte count");
      const char* s_pos = strchr(cb.seq, 'S');
      const char* d_pos = strchr(cb.seq, 'D');
      const char* t_pos = strrchr(cb.seq, 'T');
      CHECK(s_pos && d_pos && t_pos && s_pos < d_pos && d_pos < t_pos,
            "callback order start < data < stop");
      if (stream) {
        void** sv = *(void***)stream;
        using ReadFn = i32(TRT_GUEST_ABI*)(void*, void*, u32, u32*);
        char buf[64] = {0};
        u32 got = 0;
        CHECK(((ReadFn)sv[3])(stream, buf, 63, &got) == 1 && got == 24 &&
                  memcmp(buf, "async file payload 12345", 24) == 0,
              "async stream reads exact file bytes, S_FALSE at EOF");
        // Write must fail honestly on a download stream.
        CHECK(((i32(TRT_GUEST_ABI*)(void*, const void*, u32, u32*))sv[4])(
                  stream, "x", 1, &got) == (i32)0x80030005u,
              "download stream Write -> STG_E_ACCESSDENIED");
        ((u32(TRT_GUEST_ABI*)(void*))sv[2])(stream);
      }
      if (cb.data_stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.data_stream)[2])(
            cb.data_stream);
      if (cb.binding)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.binding)[2])(cb.binding);
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bctx)[2])(bctx);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }

    // Async http drip: E_PENDING reads, then full body.
    {
      char url[256];
      snprintf(url, sizeof(url), "%s/drip", base);
      u16 wurl[256];
      a2w(url, wurl, 256);
      void* mon = nullptr;
      create_moniker(nullptr, wurl, &mon);
      void* bctx = nullptr;
      rec_cb cb = make_cb();
      cb.bindf = 0x1 | 0x2;
      cb.bindf_set = 1;
      CHECK(create_async_bctx(0, &cb, nullptr, &bctx) == 0 && bctx,
            "CreateAsyncBindCtx with callback");
      void* stream = nullptr;
      void** mv = *(void***)mon;
      using BindFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, const void*,
                                         void**);
      static const u8 kIidIStream[16] = {0x0C, 0x00, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
      i32 hr = ((BindFn)mv[9])(mon, bctx, nullptr, kIidIStream, &stream);
      CHECK(hr == 0x000401E8 && stream, "drip bind is asynchronous");
      CHECK(cb.stopped == 0, "drip bind returns before completion");
      CHECK(wait_data(&cb, 1, 5000), "first drip chunk notified");
      void** sv = *(void***)stream;
      using ReadFn = i32(TRT_GUEST_ABI*)(void*, void*, u32, u32*);
      using SeekFn = i32(TRT_GUEST_ABI*)(void*, i64, u32, u64*);
      char buf[64] = {0};
      u32 got = 0;
      hr = ((ReadFn)sv[3])(stream, buf, 30, &got);
      CHECK(hr == (i32)0x8000000Au && got >= 10 && got < 30 &&
                memcmp(buf, "0123456789", 10) == 0,
            "async-storage Read -> E_PENDING with bytes available so far");
      CHECK(wait_stopped(&cb, 5000) && cb.stop_hr == 0,
            "drip bind completes S_OK");
      CHECK(cb.data_size[cb.data_calls - 1] == 30,
            "drip final dwSize == 30 real bytes");
      u64 pos = 99;
      CHECK(((SeekFn)sv[5])(stream, 0, 0, &pos) == 0 && pos == 0,
            "async stream Seek to start after completion");
      memset(buf, 0, sizeof(buf));
      got = 0;
      CHECK(((ReadFn)sv[3])(stream, buf, 30, &got) == 0 && got == 30 &&
                memcmp(buf, "0123456789ABCDEFGHIJ0123456789", 30) == 0,
            "async stream full body exact");
      ((u32(TRT_GUEST_ABI*)(void*))sv[2])(stream);
      if (cb.data_stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.data_stream)[2])(
            cb.data_stream);
      if (cb.binding)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.binding)[2])(cb.binding);
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bctx)[2])(bctx);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }

    // Abort mid-transfer: stops delivery, E_ABORT, no LAST flag.
    {
      char url[256];
      snprintf(url, sizeof(url), "%s/drip", base);
      u16 wurl[256];
      a2w(url, wurl, 256);
      void* mon = nullptr;
      create_moniker(nullptr, wurl, &mon);
      void* bctx = nullptr;
      create_bctx(0, &bctx);
      rec_cb cb = make_cb();
      cb.bindf = 0x1 | 0x2;
      cb.bindf_set = 1;
      register_cb(bctx, &cb, nullptr, 0);
      void* stream = nullptr;
      void** mv = *(void***)mon;
      using BindFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, const void*,
                                         void**);
      static const u8 kIidIStream[16] = {0x0C, 0x00, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
      ((BindFn)mv[9])(mon, bctx, nullptr, kIidIStream, &stream);
      CHECK(wait_data(&cb, 1, 5000) && cb.binding,
            "abort test: first chunk + IBinding captured");
      void** bv = *(void***)cb.binding;
      CHECK(((i32(TRT_GUEST_ABI*)(void*))bv[3])(cb.binding) == 0,
            "IBinding::Abort");
      CHECK(wait_stopped(&cb, 5000) && cb.stop_hr == (i32)0x80004004u,
            "aborted bind stops with E_ABORT");
      int saw_last = 0;
      for (int i = 0; i < cb.data_calls; ++i)
        if (cb.data_bscf[i] & 4) saw_last = 1;
      CHECK(!saw_last && cb.data_size[cb.data_calls - 1] < 30,
            "abort: no LAST notification, partial byte count truthful");
      if (stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)stream)[2])(stream);
      if (cb.data_stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.data_stream)[2])(
            cb.data_stream);
      ((u32(TRT_GUEST_ABI*)(void*))bv[2])(cb.binding);
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bctx)[2])(bctx);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }

    // Suspend/Resume parks the worker between chunks.
    {
      char url[256];
      snprintf(url, sizeof(url), "%s/drip", base);
      u16 wurl[256];
      a2w(url, wurl, 256);
      void* mon = nullptr;
      create_moniker(nullptr, wurl, &mon);
      void* bctx = nullptr;
      create_bctx(0, &bctx);
      rec_cb cb = make_cb();
      cb.bindf = 0x1 | 0x2;
      cb.bindf_set = 1;
      register_cb(bctx, &cb, nullptr, 0);
      void* stream = nullptr;
      void** mv = *(void***)mon;
      using BindFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, const void*,
                                         void**);
      static const u8 kIidIStream[16] = {0x0C, 0x00, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
      ((BindFn)mv[9])(mon, bctx, nullptr, kIidIStream, &stream);
      CHECK(wait_data(&cb, 1, 5000) && cb.binding,
            "suspend test: first chunk + IBinding");
      void** bv = *(void***)cb.binding;
      CHECK(((i32(TRT_GUEST_ABI*)(void*))bv[4])(cb.binding) == 0,
            "IBinding::Suspend on async binding");
      usleep(800000);  // drip would finish in ~500ms unsuspended
      CHECK(cb.stopped == 0 &&
                cb.data_size[cb.data_calls - 1] <= 20,
            "suspended binding does not complete or deliver final chunk");
      CHECK(((i32(TRT_GUEST_ABI*)(void*))bv[5])(cb.binding) == 0,
            "IBinding::Resume");
      CHECK(wait_stopped(&cb, 5000) && cb.stop_hr == 0 &&
                cb.data_size[cb.data_calls - 1] == 30,
            "resumed binding completes with full body");
      if (stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)stream)[2])(stream);
      if (cb.data_stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.data_stream)[2])(
            cb.data_stream);
      ((u32(TRT_GUEST_ABI*)(void*))bv[2])(cb.binding);
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bctx)[2])(bctx);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }

    // Async 404: honest failure through OnStopBinding, no data.
    {
      char url[256];
      snprintf(url, sizeof(url), "%s/missing", base);
      u16 wurl[256];
      a2w(url, wurl, 256);
      void* mon = nullptr;
      create_moniker(nullptr, wurl, &mon);
      void* bctx = nullptr;
      create_bctx(0, &bctx);
      rec_cb cb = make_cb();
      cb.bindf = 0x1;
      cb.bindf_set = 1;
      register_cb(bctx, &cb, nullptr, 0);
      void* stream = nullptr;
      void** mv = *(void***)mon;
      using BindFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, const void*,
                                         void**);
      static const u8 kIidIStream[16] = {0x0C, 0x00, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
      i32 hr = ((BindFn)mv[9])(mon, bctx, nullptr, kIidIStream, &stream);
      CHECK(hr == 0x000401E8, "404 bind starts async");
      CHECK(wait_stopped(&cb, 5000) &&
                cb.stop_hr == (i32)0x800C0005u && cb.data_calls == 0,
            "async 404 -> OnStopBinding INET_E_RESOURCE_NOT_FOUND, no data");
      if (stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)stream)[2])(stream);
      if (cb.binding)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.binding)[2])(cb.binding);
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bctx)[2])(bctx);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }

    // Sync BindToStorage: no callback, and callback clearing ASYNC.
    {
      u16 wurl[128];
      a2w("file:///C:/async-src.txt", wurl, 128);
      void* mon = nullptr;
      create_moniker(nullptr, wurl, &mon);
      void** mv = *(void***)mon;
      using BindFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, const void*,
                                         void**);
      static const u8 kIidIStream[16] = {0x0C, 0x00, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
      void* stream = nullptr;
      CHECK(((BindFn)mv[9])(mon, nullptr, nullptr, kIidIStream, &stream) ==
                    0 &&
                stream,
            "sync BindToStorage without bind context");
      if (stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)stream)[2])(stream);
      void* bctx = nullptr;
      create_bctx(0, &bctx);
      rec_cb cb = make_cb();
      cb.bindf = 0;  // explicitly synchronous
      cb.bindf_set = 1;
      register_cb(bctx, &cb, nullptr, 0);
      stream = nullptr;
      i32 hr = ((BindFn)mv[9])(mon, bctx, nullptr, kIidIStream, &stream);
      CHECK(hr == 0 && cb.stopped == 1 && cb.stop_hr == 0 &&
                cb.data_calls >= 1 &&
                (cb.data_bscf[cb.data_calls - 1] & 4),
            "sync bind with callback completes inline, LAST fired");
      if (stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)stream)[2])(stream);
      if (cb.data_stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.data_stream)[2])(
            cb.data_stream);
      if (cb.binding)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.binding)[2])(cb.binding);
      // Revoke: after revoke the callback receives nothing.
      CHECK(revoke_cb(bctx, &cb) == 0, "RevokeBindStatusCallback");
      rec_cb cb2 = make_cb();
      cb2.bindf = 0x1;
      cb2.bindf_set = 1;
      stream = nullptr;
      hr = ((BindFn)mv[9])(mon, bctx, nullptr, kIidIStream, &stream);
      CHECK(hr == 0 && cb.started == 1,
            "after revoke, bind is sync and old callback not called");
      if (stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)stream)[2])(stream);
      // Register previous hand-back.
      void* prev = nullptr;
      CHECK(register_cb(bctx, &cb, &prev, 0) == 0 && prev == nullptr,
            "register after revoke: no previous");
      prev = nullptr;
      CHECK(register_cb(bctx, &cb2, &prev, 0) == 0 && prev == &cb,
            "register returns previous callback");
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bctx)[2])(bctx);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }

    // BindToObject async: ppv NULL, OnObjectAvailable delivers stream.
    {
      char url[256];
      snprintf(url, sizeof(url), "%s/payload.txt", base);
      u16 wurl[256];
      a2w(url, wurl, 256);
      void* mon = nullptr;
      create_moniker(nullptr, wurl, &mon);
      void* bctx = nullptr;
      create_bctx(0, &bctx);
      rec_cb cb = make_cb();
      cb.bindf = 0x1;
      cb.bindf_set = 1;
      register_cb(bctx, &cb, nullptr, 0);
      void** mv = *(void***)mon;
      using BindFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, const void*,
                                         void**);
      static const u8 kIidIStream[16] = {0x0C, 0x00, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
      void* obj = (void*)1;
      i32 hr = ((BindFn)mv[8])(mon, bctx, nullptr, kIidIStream, &obj);
      CHECK(hr == 0x000401E8 && obj == nullptr,
            "async BindToObject -> MK_S_ASYNCHRONOUS, ppv NULL");
      CHECK(wait_stopped(&cb, 5000) && cb.stop_hr == 0 &&
                cb.object_calls == 1 && cb.object_ptr,
            "OnObjectAvailable delivers the stream before stop");
      if (cb.object_ptr) {
        void** sv = *(void***)cb.object_ptr;
        char buf[64] = {0};
        u32 got = 0;
        CHECK(((i32(TRT_GUEST_ABI*)(void*, void*, u32, u32*))sv[3])(
                  cb.object_ptr, buf, 63, &got) == 1 &&
                  got == strlen(kBody) && strcmp(buf, kBody) == 0,
              "OnObjectAvailable stream has exact bytes");
        ((u32(TRT_GUEST_ABI*)(void*))sv[2])(cb.object_ptr);
      }
      // Non-stream interface: honest E_NOINTERFACE, no fake object.
      static const u8 kIidBogus[16] = {0xAA, 0xBB, 0xCC, 0xDD, 1, 2, 3, 4,
                                       5, 6, 7, 8, 9, 10, 11, 12};
      obj = (void*)1;
      CHECK(((BindFn)mv[8])(mon, bctx, nullptr, kIidBogus, &obj) ==
                    (i32)0x80004002u &&
                obj == nullptr,
            "BindToObject unknown IID -> E_NOINTERFACE");
      if (cb.data_stream)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.data_stream)[2])(
            cb.data_stream);
      if (cb.binding)
        ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.binding)[2])(cb.binding);
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bctx)[2])(bctx);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }

    // IBindCtx object-param table + enum (ole32 side of the contract).
    {
      void* bctx = nullptr;
      create_bctx(0, &bctx);
      void** bv = *(void***)bctx;
      using RegParamFn = i32(TRT_GUEST_ABI*)(void*, const u16*, void*);
      using GetParamFn = i32(TRT_GUEST_ABI*)(void*, const u16*, void**);
      rec_cb cb = make_cb();
      u16 wkey[32];
      a2w("MyParam", wkey, 32);
      CHECK(((RegParamFn)bv[9])(bctx, wkey, &cb) == 0,
            "IBindCtx::RegisterObjectParam");
      void* got_obj = nullptr;
      CHECK(((GetParamFn)bv[10])(bctx, wkey, &got_obj) == 0 &&
                got_obj == &cb,
            "IBindCtx::GetObjectParam round-trip");
      void* en = nullptr;
      CHECK(((i32(TRT_GUEST_ABI*)(void*, void**))bv[11])(bctx, &en) == 0 &&
                en,
            "IBindCtx::EnumObjectParam");
      if (en) {
        void** ev = *(void***)en;
        u16* keys[2] = {nullptr, nullptr};
        u32 fetched = 0;
        using NextFn = i32(TRT_GUEST_ABI*)(void*, u32, u16**, u32*);
        CHECK(((NextFn)ev[3])(en, 2, keys, &fetched) == 1 && fetched == 1 &&
                  keys[0] && w_eq(keys[0], "MyParam"),
              "IEnumString::Next yields the registered key");
        if (keys[0]) free((u64*)keys[0] - 1);
        ((u32(TRT_GUEST_ABI*)(void*))ev[2])(en);
      }
      CHECK(((i32(TRT_GUEST_ABI*)(void*, const u16*))bv[12])(bctx, wkey) ==
                0,
            "IBindCtx::RevokeObjectParam");
      got_obj = (void*)1;
      CHECK(((GetParamFn)bv[10])(bctx, wkey, &got_obj) ==
                    (i32)0x80004005u &&
                got_obj == nullptr,
            "GetObjectParam after revoke -> E_FAIL");
      ((u32(TRT_GUEST_ABI*)(void*))bv[2])(bctx);
    }

    // IPersistStream Save/Load round-trip ([MS-OSHARED] format).
    {
      char url[256];
      snprintf(url, sizeof(url), "%s/payload.txt", base);
      u16 wurl[256];
      a2w(url, wurl, 256);
      void* mon = nullptr;
      create_moniker(nullptr, wurl, &mon);
      fake_stream fs{};
      fs.vtbl = g_fake_vtbl;
      fs.ref = 1;
      void** mv = *(void***)mon;
      using SaveFn = i32(TRT_GUEST_ABI*)(void*, void*, int);
      u64 size_max = 0;
      CHECK(((i32(TRT_GUEST_ABI*)(void*, u64*))mv[7])(mon, &size_max) == 0 &&
                size_max == 4 + (strlen(url) + 1) * 2,
            "GetSizeMax is the real serialized size");
      CHECK(((SaveFn)mv[6])(mon, &fs, 1) == 0 && fs.len == size_max,
            "IPersistStream::Save writes length + UTF-16 URL");
      void* mon2 = nullptr;
      u16 wother[128];
      a2w("file:///C:/other.txt", wother, 128);
      create_moniker(nullptr, wother, &mon2);
      fs.pos = 0;
      using LoadFn = i32(TRT_GUEST_ABI*)(void*, void*);
      void** mv2 = *(void***)mon2;
      CHECK(((LoadFn)mv2[5])(mon2, &fs) == 0, "IPersistStream::Load");
      u16* disp = nullptr;
      using DisplayFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, u16**);
      CHECK(((DisplayFn)mv2[20])(mon2, nullptr, nullptr, &disp) == 0 &&
                disp && w_eq(disp, url),
            "loaded moniker has the saved URL");
      if (disp) free((u64*)disp - 1);
      ((u32(TRT_GUEST_ABI*)(void*))mv2[2])(mon2);
      ((u32(TRT_GUEST_ABI*)(void*))mv[2])(mon);
    }
  }

  // 15. URLOpenStream async + URLOpenPullStream + session CreateBinding.
  {
    auto open_async = sym<OpenStreamA>("URLOpenStreamA");
    auto open_pull = sym<OpenStreamA>("URLOpenPullStreamA");
    CHECK(open_async && open_pull, "URLOpenStream/PullStream resolve");
    char url[256];
    snprintf(url, sizeof(url), "%s/drip", base);
    rec_cb cb = make_cb();
    cb.bindf = 0x1 | 0x2;
    cb.bindf_set = 1;
    void* stream = nullptr;
    i32 hr = open_async(nullptr, url, &stream, 0, &cb);
    CHECK(hr == 0 && stream && cb.stopped == 0,
          "URLOpenStream returns immediately, download in flight");
    CHECK(wait_stopped(&cb, 5000) && cb.stop_hr == 0 && cb.data_calls >= 2 &&
              (cb.data_bscf[cb.data_calls - 1] & 4),
          "URLOpenStream OnDataAvailable sequence + S_OK stop");
    if (stream) {
      void** sv = *(void***)stream;
      char buf[64] = {0};
      u32 got = 0;
      ((i32(TRT_GUEST_ABI*)(void*, i64, u32, u64*))sv[5])(stream, 0, 0,
                                                          nullptr);
      CHECK(((i32(TRT_GUEST_ABI*)(void*, void*, u32, u32*))sv[3])(
                stream, buf, 30, &got) == 0 &&
                got == 30 &&
                memcmp(buf, "0123456789ABCDEFGHIJ0123456789", 30) == 0,
            "URLOpenStream stream exact bytes");
      ((u32(TRT_GUEST_ABI*)(void*))sv[2])(stream);
    }
    if (cb.data_stream)
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.data_stream)[2])(
          cb.data_stream);
    if (cb.binding)
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb.binding)[2])(cb.binding);

    // Pull stream: blocking reads, no callback needed.
    snprintf(url, sizeof(url), "%s/payload.txt", base);
    stream = nullptr;
    hr = open_pull(nullptr, url, &stream, 0, nullptr);
    CHECK(hr == 0 && stream, "URLOpenPullStream opens");
    if (stream) {
      void** sv = *(void***)stream;
      char buf[64] = {0};
      u32 got = 0;
      CHECK(((i32(TRT_GUEST_ABI*)(void*, void*, u32, u32*))sv[3])(
                stream, buf, 63, &got) == 1 &&
                got == strlen(kBody) && strcmp(buf, kBody) == 0,
            "pull stream blocking Read returns full body");
      ((u32(TRT_GUEST_ABI*)(void*))sv[2])(stream);
    }

    // IInternetSession::CreateBinding async + IBinding surface.
    using SessionFn = i32(TRT_GUEST_ABI*)(u32, void**, u32);
    auto get_session = sym<SessionFn>("CoInternetGetSession");
    void* session = nullptr;
    CHECK(get_session(0, &session, 0) == 0 && session, "session for binding");
    using CreateBindCtxFn = i32(TRT_GUEST_ABI*)(u32, void**);
    auto create_bctx = reinterpret_cast<CreateBindCtxFn>(
        trt_resolve_export("ole32.dll", "CreateBindCtx", 0));
    using RegisterCbFn = i32(TRT_GUEST_ABI*)(void*, void*, void**, u32);
    auto register_cb = sym<RegisterCbFn>("RegisterBindStatusCallback");
    void* bctx = nullptr;
    create_bctx(0, &bctx);
    rec_cb cb2 = make_cb();
    cb2.bindf = 0x1;
    cb2.bindf_set = 1;
    register_cb(bctx, &cb2, nullptr, 0);
    snprintf(url, sizeof(url), "%s/drip", base);
    u16 wurl[256];
    a2w(url, wurl, 256);
    void** sv2 = *(void***)session;
    using CreateBindingFn = i32(TRT_GUEST_ABI*)(void*, void*, const u16*,
                                                void*, void**, void**, u32);
    void* unk = nullptr;
    void* binding = nullptr;
    hr = ((CreateBindingFn)sv2[7])(session, bctx, wurl, nullptr, &unk,
                                   &binding, 0);
    CHECK(hr == 0 && unk && binding && cb2.stopped == 0,
          "CreateBinding starts async, stream+binding returned");
    if (binding) {
      void** bv = *(void***)binding;
      static const u8 kIidIBinding[16] = {0xC0, 0xC9, 0xEA, 0x79, 0xF9, 0xBA,
                                          0xCE, 0x11, 0x8C, 0x82, 0x00, 0xAA,
                                          0x00, 0x4B, 0xA9, 0x0B};
      void* qi = nullptr;
      CHECK(((i32(TRT_GUEST_ABI*)(void*, const void*, void**))bv[0])(
                binding, kIidIBinding, &qi) == 0 &&
                qi == binding,
            "IBinding::QueryInterface(IID_IBinding)");
      if (qi) ((u32(TRT_GUEST_ABI*)(void*))bv[2])(qi);
      CHECK(((i32(TRT_GUEST_ABI*)(void*, i32))bv[6])(binding, 2) == 0,
            "IBinding::SetPriority");
      i32 prio = 99;
      CHECK(((i32(TRT_GUEST_ABI*)(void*, i32*))bv[7])(binding, &prio) == 0 &&
                prio == 2,
            "IBinding::GetPriority round-trip");
    }
    CHECK(wait_stopped(&cb2, 5000) && cb2.stop_hr == 0,
          "CreateBinding download completes");
    if (binding) {
      void** bv = *(void***)binding;
      u32 result = 0xFFFFFFFF;
      u16* err = nullptr;
      using GetResultFn = i32(TRT_GUEST_ABI*)(void*, u32*, u32*, u16**);
      CHECK(((GetResultFn)bv[8])(binding, nullptr, &result, &err) == 0 &&
                result == 0 && err == nullptr,
            "IBinding::GetBindResult S_OK after completion");
      ((u32(TRT_GUEST_ABI*)(void*))bv[2])(binding);
    }
    if (unk) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)unk)[2])(unk);
    if (cb2.data_stream)
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb2.data_stream)[2])(
          cb2.data_stream);
    if (cb2.binding)
      ((u32(TRT_GUEST_ABI*)(void*))(*(void***)cb2.binding)[2])(cb2.binding);
    ((u32(TRT_GUEST_ABI*)(void*))(*(void***)bctx)[2])(bctx);
    ((u32(TRT_GUEST_ABI*)(void*))sv2[2])(session);
  }

  // 16. FindMimeFromData extra vectors + proposal rules.
  {
    auto find_mime = sym<FindMime>("FindMimeFromData");
    struct {
      const u8* data;
      u32 size;
      const char* want;
    } cases[] = {
        {(const u8*)"RIFF\x24\x00\x00\x00WEBPVP8 ", 16, "image/webp"},
        {(const u8*)"RIFF\x24\x00\x00\x00WAVEfmt ", 16, "audio/x-wav"},
        {(const u8*)"%PDF-1.7\n", 9, "application/pdf"},
        {(const u8*)"<svg xmlns='x'>", 15, "image/svg+xml"},
        {(const u8*)"\x1f\x8b\x08\x00", 4, "application/x-gzip"},
        {(const u8*)"fLaC\x00\x00", 6, "audio/flac"},
    };
    for (auto& c : cases) {
      u16* mime = nullptr;
      i32 hr = find_mime(nullptr, nullptr, c.data, c.size, nullptr, 0,
                         &mime, 0);
      CHECK(hr == 0 && mime && w_eq(mime, c.want), c.want);
      if (mime) free((u64*)mime - 1);
    }
    // No data: proposal wins; no data + no proposal: octet-stream.
    u16 proposed[64];
    a2w("text/html", proposed, 64);
    u16* mime = nullptr;
    find_mime(nullptr, nullptr, nullptr, 0, proposed, 0, &mime, 0);
    CHECK(mime && w_eq(mime, "text/html"), "empty data keeps proposal");
    if (mime) free((u64*)mime - 1);
    mime = nullptr;
    find_mime(nullptr, nullptr, nullptr, 0, nullptr, 0, &mime, 0);
    CHECK(mime && w_eq(mime, "application/octet-stream"),
          "empty data no proposal -> octet-stream");
    if (mime) free((u64*)mime - 1);
    // FMFD_SERVERMIME: server type beats a text sniff.
    mime = nullptr;
    find_mime(nullptr, nullptr, (const u8*)"plain text\n", 11, proposed,
              0x08, &mime, 0);
    CHECK(mime && w_eq(mime, "text/html"),
          "FMFD_SERVERMIME proposal beats text/plain sniff");
    if (mime) free((u64*)mime - 1);
  }

  printf("test_urlmon: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
