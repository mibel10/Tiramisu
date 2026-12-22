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
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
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
};
static i32 TRT_GUEST_ABI rec_qi(void*, const void*, void** out) {
  if (out) *out = nullptr;
  return (i32)0x80004002u;
}
static u32 TRT_GUEST_ABI rec_addref(void* s) { return ++((rec_cb*)s)->ref; }
static u32 TRT_GUEST_ABI rec_release(void* s) { return --((rec_cb*)s)->ref; }
static i32 TRT_GUEST_ABI rec_start(void* s, u32, void* binding) {
  ((rec_cb*)s)->started++;
  CHECK(binding != nullptr, "OnStartBinding gets an IBinding");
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
  r->stopped++;
  r->stop_hr = hr;
  return 0;
}
static i32 TRT_GUEST_ABI rec_notimpl(void*) { return (i32)0x80004001u; }
static void* g_rec_vtbl[11] = {
    (void*)&rec_qi,      (void*)&rec_addref,  (void*)&rec_release,
    (void*)&rec_start,   (void*)&rec_notimpl, (void*)&rec_notimpl,
    (void*)&rec_progress, (void*)&rec_stop,   (void*)&rec_notimpl,
    (void*)&rec_notimpl, (void*)&rec_notimpl,
};
static rec_cb make_cb() {
  rec_cb r{};
  r.vtbl = g_rec_vtbl;
  r.ref = 1;
  return r;
}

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
  trt_bridge_boot(nullptr);
  trt_bridge_register_kernel32();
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

  printf("test_urlmon: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
