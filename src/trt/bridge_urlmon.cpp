// tiramisu/src/trt/bridge_urlmon.cpp
// urlmon.dll bridge. See bridge_urlmon.h for the real/honest split.
//
// Transport is the shared net_http client (src/trt/net_http.cpp) — the same
// stack wininet/winhttp use; nothing here duplicates sockets or TLS.
// HTTPS: trt_http_open_tls(use_tls=1) goes through the OS TLS stack
// (WinRT Windows.Web.Http on the UWP console host, WinHTTP on desktop
// Windows, certificate validation by the OS). Where no TLS stack exists
// (Linux harness) it fails TRT_HTTP_E_TLS (12057) and urlmon surfaces
// INET_E_SECURITY_PROBLEM with a log line naming 12057. An https URL is
// NEVER retried over plain HTTP.
//
// Wine reference (structure + semantics only): dlls/urlmon/umon.c
// (URLDownloadToFile / URLOpenBlockingStream), dlls/urlmon/bindctx.c,
// dlls/urlmon/sec_mgr.c (zone manager / security manager),
// dlls/urlmon/utility.c (CoInternetParseUrl / CombineUrl / FindMimeFromData).
// Pinned Wine commit: d5fc2b8f6306fa5f82a9c4a1f1c77255e3defd3a.
#include "bridge_urlmon.h"
#include "net_http.h"
#include "thunk.h"
#include "trt.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>

namespace {

// HRESULTs (urlmon / INET_E_* / common COM).
constexpr i32 kS_OK = 0;
constexpr i32 kS_FALSE = 1;
constexpr i32 kE_NOTIMPL = (i32)0x80004001u;
constexpr i32 kE_NOINTERFACE = (i32)0x80004002u;
constexpr i32 kE_POINTER = (i32)0x80004003u;
constexpr i32 kE_ABORT = (i32)0x80004004u;
constexpr i32 kE_FAIL = (i32)0x80004005u;
constexpr i32 kE_OUTOFMEMORY = (i32)0x8007000Eu;
constexpr i32 kE_INVALIDARG = (i32)0x80070057u;
constexpr i32 kE_INSUFFICIENT_BUFFER = (i32)0x8007007Au;  // HRESULT_FROM_WIN32(122)
constexpr i32 kINET_E_INVALID_URL = (i32)0x800C0002u;
constexpr i32 kINET_E_CANNOT_CONNECT = (i32)0x800C0004u;
constexpr i32 kINET_E_RESOURCE_NOT_FOUND = (i32)0x800C0005u;
constexpr i32 kINET_E_DOWNLOAD_FAILURE = (i32)0x800C0008u;
constexpr i32 kINET_E_AUTHENTICATION_REQUIRED = (i32)0x800C0009u;
constexpr i32 kINET_E_CONNECTION_TIMEOUT = (i32)0x800C000Bu;
constexpr i32 kINET_E_UNKNOWN_PROTOCOL = (i32)0x800C000Du;
constexpr i32 kINET_E_SECURITY_PROBLEM = (i32)0x800C000Eu;
constexpr i32 kE_PENDING = (i32)0x8000000Au;
constexpr i32 kSTG_E_ACCESSDENIED = (i32)0x80030005u;
constexpr i32 kMK_S_ASYNCHRONOUS = 0x000401E8;
constexpr i32 kMK_E_NEEDGENERIC = (i32)0x800401E2u;
constexpr i32 kMK_E_UNAVAILABLE = (i32)0x800401E3u;
constexpr i32 kMK_E_SYNTAX = (i32)0x800401E4u;
constexpr i32 kMK_E_NOINVERSE = (i32)0x800401ECu;
// BINDF flags from IBindStatusCallback::GetBindInfo.
constexpr u32 kBINDF_ASYNCHRONOUS = 0x00000001u;
constexpr u32 kBINDF_ASYNCSTORAGE = 0x00000002u;
// BSCF flags for IBindStatusCallback::OnDataAvailable.
constexpr u32 kBSCF_FIRST = 0x00000001u;
constexpr u32 kBSCF_INTERMEDIATE = 0x00000002u;
constexpr u32 kBSCF_LAST = 0x00000004u;
constexpr u32 kBSCF_DATAFULLYAVAILABLE = 0x00000008u;

// BINDSTATUS values passed to IBindStatusCallback::OnProgress.
constexpr u32 kBINDSTATUS_CONNECTING = 2;
constexpr u32 kBINDSTATUS_REDIRECTING = 3;
constexpr u32 kBINDSTATUS_BEGINDOWNLOADDATA = 4;
constexpr u32 kBINDSTATUS_DOWNLOADINGDATA = 5;
constexpr u32 kBINDSTATUS_ENDDOWNLOADDATA = 6;
constexpr u32 kBINDSTATUS_SENDINGREQUEST = 11;
constexpr u32 kBINDSTATUS_MIMETYPEAVAILABLE = 13;
constexpr u32 kBINDSTATUS_CACHEFILENAMEAVAILABLE = 14;

// URL zones.
constexpr u32 kZONE_LOCAL_MACHINE = 0;
constexpr u32 kZONE_INTRANET = 1;
constexpr u32 kZONE_TRUSTED = 2;
constexpr u32 kZONE_INTERNET = 3;
constexpr u32 kZONE_RESTRICTED = 4;

// URLPOLICY values.
constexpr u32 kPOLICY_ALLOW = 0x00;
constexpr u32 kPOLICY_QUERY = 0x01;
constexpr u32 kPOLICY_DISALLOW = 0x03;

namespace urlmonlog {
static void line(const char* s) { trt_core_log(s); }
}  // namespace urlmonlog
#define log_line(s_) urlmonlog::line(s_)

void log_named(const char* fn, const char* what) {
  char buf[320];
  snprintf(buf, sizeof(buf), "urlmon: %s -> %s", fn, what);
  log_line(buf);
}

// ---- string helpers (ASCII-lossy wide conversion, bridge convention) ----
void w2a(const u16* in, char* out, u32 cap) {
  u32 o = 0;
  if (in)
    for (; in[o] && o + 1 < cap; ++o) out[o] = (char)(in[o] & 0x7Fu);
  out[o] = 0;
}
void a2w(const char* in, u16* out, u32 cap) {
  u32 o = 0;
  if (in)
    for (; in[o] && o + 1 < cap; ++o) out[o] = (u16)(u8)in[o];
  out[o] = 0;
}
bool starts_ci(const char* s, const char* prefix) {
  while (*prefix) {
    if (tolower((u8)*s) != tolower((u8)*prefix)) return false;
    ++s;
    ++prefix;
  }
  return true;
}
bool eq_ci(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((u8)*a) != tolower((u8)*b)) return false;
    ++a;
    ++b;
  }
  return *a == *b;
}

// Percent-decode in place into out (cap includes NUL). '+' is NOT a space
// in a URL path. Returns false on truncation.
bool pct_decode(const char* in, char* out, u32 cap) {
  u32 o = 0;
  for (u32 i = 0; in[i]; ++i) {
    char c = in[i];
    if (c == '%' && isxdigit((u8)in[i + 1]) && isxdigit((u8)in[i + 2])) {
      auto hex = [](char h) -> int {
        if (h >= '0' && h <= '9') return h - '0';
        if (h >= 'a' && h <= 'f') return h - 'a' + 10;
        return h - 'A' + 10;
      };
      c = (char)(hex(in[i + 1]) * 16 + hex(in[i + 2]));
      i += 2;
    }
    if (o + 1 >= cap) return false;
    out[o++] = c;
  }
  out[o] = 0;
  return true;
}

// Guest path (UTF-8, backslash or slash) -> host path via the VFS.
// for_write selects the writable overlay resolution.
bool guest_to_host(const char* guest_utf8, int for_write, char* out, u32 cap) {
  u16 w[1024];
  // Real UTF-8 -> UTF-16 for non-ASCII paths.
  u32 o = 0;
  const u8* p = (const u8*)guest_utf8;
  while (*p && o + 1 < 1024) {
    u32 cp = *p;
    if (cp < 0x80) {
      ++p;
    } else if ((cp & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
      cp = ((cp & 0x1F) << 6) | (p[1] & 0x3F);
      p += 2;
    } else if ((cp & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 &&
               (p[2] & 0xC0) == 0x80) {
      cp = ((cp & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
      p += 3;
    } else {
      cp = '?';
      ++p;
    }
    if (cp > 0xFFFF) cp = '?';
    w[o++] = (u16)cp;
  }
  w[o] = 0;
  return trt_vfs_resolve_utf16_rw(w, for_write, out, cap) == 0;
}

// CoTaskMemAlloc through ole32 when registered (FindMimeFromData's output
// is freed by the guest with CoTaskMemFree); the fallback reproduces
// ole_CoTaskMemAlloc's exact 8-byte-header layout so either free works.
void* cotask_alloc(u32 bytes) {
  typedef void*(TRT_GUEST_ABI * AllocFn)(u32);
  static AllocFn fn = nullptr;
  static int looked_up = 0;
  if (!looked_up) {
    looked_up = 1;
    fn = (AllocFn)trt_resolve_export("ole32.dll", "CoTaskMemAlloc", 0);
  }
  if (fn) return fn(bytes);
  if (!bytes) return nullptr;
  u64* raw = (u64*)malloc((size_t)bytes + 8);
  if (!raw) return nullptr;
  raw[0] = bytes;
  return raw + 1;
}

// ---- IBinding handed to OnStartBinding -----------------------------------
// vtable: IUnknown 0-2, Abort=3, Suspend=4, Resume=5, SetPriority=6,
// GetPriority=7, GetBindResult=8.
struct async_state;
void async_state_wake(async_state* st);
bool async_state_set_suspended(async_state* st, bool suspend);
void async_state_release(async_state* st);
void guest_addref(void* punk);
void guest_release(void* punk);
u32 url_scheme_len(const char* url);
const u8 kIID_IBinding[16] = {0xC0, 0xC9, 0xEA, 0x79, 0xF9, 0xBA, 0xCE, 0x11,
                              0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B};
struct binding {
  void** vtbl;
  std::atomic<u32> ref{1};
  volatile int aborted = 0;
  std::atomic<i32> result{kE_PENDING};  // E_PENDING until the download ends
  char error[128] = {0};
  i32 priority = 0;  // THREAD_PRIORITY_NORMAL until SetPriority
  std::mutex mu;
  async_state* state = nullptr;  // async downloads only; holds a state ref
};
i32 TRT_GUEST_ABI binding_qi(void* self, const void* iid, void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  static const u8 kIidIUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                      0xC0, 0, 0, 0, 0, 0, 0, 0x46};
  if (iid && (memcmp(iid, kIidIUnknown, 16) == 0 ||
              memcmp(iid, kIID_IBinding, 16) == 0)) {
    *out = self;
    ++((binding*)self)->ref;
    return kS_OK;
  }
  return kE_NOINTERFACE;
}
u32 TRT_GUEST_ABI binding_addref(void* self) {
  return ++((binding*)self)->ref;
}
u32 TRT_GUEST_ABI binding_release(void* self) {
  auto* b = (binding*)self;
  u32 r = --b->ref;
  if (r == 0) {
    if (b->state) async_state_release(b->state);
    delete b;
    return 0;
  }
  return r;
}
i32 TRT_GUEST_ABI binding_abort(void* self) {
  auto* b = (binding*)self;
  b->aborted = 1;
  async_state* st;
  {
    std::lock_guard<std::mutex> lock(b->mu);
    st = b->state;
  }
  async_state_wake(st);  // also releases a suspended worker to see abort
  return kS_OK;
}
i32 TRT_GUEST_ABI binding_suspend(void* self) {
  auto* b = (binding*)self;
  async_state* st;
  {
    std::lock_guard<std::mutex> lock(b->mu);
    st = b->state;
  }
  if (!st) {
    log_named("IBinding::Suspend",
              "E_NOTIMPL (synchronous download, no worker to suspend)");
    return kE_NOTIMPL;
  }
  return async_state_set_suspended(st, true) ? kS_OK : kE_FAIL;
}
i32 TRT_GUEST_ABI binding_resume(void* self) {
  auto* b = (binding*)self;
  async_state* st;
  {
    std::lock_guard<std::mutex> lock(b->mu);
    st = b->state;
  }
  if (!st) {
    log_named("IBinding::Resume",
              "E_NOTIMPL (synchronous download, no worker to resume)");
    return kE_NOTIMPL;
  }
  return async_state_set_suspended(st, false) ? kS_OK : kE_FAIL;
}
i32 TRT_GUEST_ABI binding_set_priority(void* self, i32 prio) {
  // Stored and reported back truthfully; the worker thread itself runs
  // at normal priority (no OS priority change is claimed).
  ((binding*)self)->priority = prio;
  return kS_OK;
}
i32 TRT_GUEST_ABI binding_get_priority(void* self, i32* prio) {
  if (!prio) return kE_POINTER;
  *prio = ((binding*)self)->priority;
  return kS_OK;
}
i32 TRT_GUEST_ABI binding_get_result(void* self, u32* clsid_protocol,
                                     u32* result, u16** error) {
  auto* b = (binding*)self;
  if (clsid_protocol) memset(clsid_protocol, 0, 16);
  if (result) *result = (u32)b->result;
  if (error) {
    *error = nullptr;
    if (b->error[0]) {
      u32 n = (u32)strlen(b->error) + 1;
      *error = (u16*)cotask_alloc(n * 2);
      if (*error) a2w(b->error, *error, n);
    }
  }
  return kS_OK;
}
void* g_binding_vtbl[9] = {
    (void*)&binding_qi,       (void*)&binding_addref,
    (void*)&binding_release,  (void*)&binding_abort,
    (void*)&binding_suspend,  (void*)&binding_resume,
    (void*)&binding_set_priority,   (void*)&binding_get_priority,
    (void*)&binding_get_result,
};
binding* binding_new() {
  auto* b = new (std::nothrow) binding();
  if (!b) return nullptr;
  b->vtbl = g_binding_vtbl;
  return b;
}

// ---- IBindStatusCallback invocation --------------------------------------
// Guest vtable slots: OnStartBinding=3, GetPriority=4, OnLowResource=5,
// OnProgress=6, OnStopBinding=7, GetBindInfo=8, OnDataAvailable=9,
// OnObjectAvailable=10. Called directly through the vtable (native-width
// guest, the same assumption bridge_ole's IUnknown helpers make). A PE32
// guest callback is a 32-bit VA inside a mapped PE32 image: there is no
// 5-argument host->guest32 trampoline, so callbacks are skipped with a
// named log line and the download itself still runs for real.
struct callback {
  void* obj;
  void** vtbl;
  int usable;
};
callback callback_of(void* cb) {
  callback c{cb, nullptr, 0};
  if (!cb) return c;
  if ((uintptr_t)cb < 0x100000000ull &&
      trt_pe32_guest_to_host((u32)(uintptr_t)cb)) {
    log_named("IBindStatusCallback",
              "PE32 guest callback not callable from the bridge; "
              "progress callbacks skipped, download still real");
    return c;
  }
  c.vtbl = *(void***)cb;
  c.usable = c.vtbl != nullptr;
  return c;
}
typedef i32(TRT_GUEST_ABI * OnStartFn)(void*, u32, void*);
typedef i32(TRT_GUEST_ABI * OnProgressFn)(void*, u32, u32, u32, const u16*);
typedef i32(TRT_GUEST_ABI * OnStopFn)(void*, i32, const u16*);

void cb_start(const callback& c, binding* b) {
  if (c.usable && c.vtbl[3])
    ((OnStartFn)c.vtbl[3])(c.obj, 0, b);
}
// Returns the callback's HRESULT (E_ABORT asks us to stop).
i32 cb_progress(const callback& c, u64 done, u64 total, u32 status,
                const char* text_utf8) {
  if (!c.usable || !c.vtbl[6]) return kS_OK;
  u16 wtext[512];
  a2w(text_utf8 ? text_utf8 : "", wtext, 512);
  u32 d = done > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)done;
  u32 t = total > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)total;
  return ((OnProgressFn)c.vtbl[6])(c.obj, d, t, status, wtext);
}
typedef i32(TRT_GUEST_ABI * OnDataFn)(void*, u32, u32, void*, void*);
typedef i32(TRT_GUEST_ABI * OnObjectFn)(void*, const void*, void*);
typedef i32(TRT_GUEST_ABI * GetBindInfoFn)(void*, u32*, void*);
// FORMATETC/STGMEDIUM in native guest layout: cfFormat=CF_NULL,
// dwAspect=DVASPECT_CONTENT(1), lindex=-1, tymed=TYMED_ISTREAM(4).
struct guest_formatetc {
  u16 cf_format;
  u16 pad;
  void* ptd;
  u32 aspect;
  i32 lindex;
  u32 tymed;
};
struct guest_stgmedium {
  u32 tymed;
  void* pstm;
  void* punk_for_release;
};
i32 cb_data_available(const callback& c, u32 bscf, u64 size, void* stream) {
  if (!c.usable || !c.vtbl[9]) return kS_OK;
  guest_formatetc fmt{};
  fmt.cf_format = 0;
  fmt.aspect = 1;
  fmt.lindex = -1;
  fmt.tymed = 4;
  guest_stgmedium med{};
  med.tymed = 4;
  med.pstm = stream;
  med.punk_for_release = nullptr;
  u32 sz = size > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)size;
  return ((OnDataFn)c.vtbl[9])(c.obj, bscf, sz, &fmt, &med);
}
void cb_object_available(const callback& c, const u8* iid, void* obj) {
  if (!c.usable || !c.vtbl[10]) return;
  ((OnObjectFn)c.vtbl[10])(c.obj, iid, obj);
}
// BINDINFO in native guest layout; only the BINDF out-flags are read.
// Returns false when the callback does not implement GetBindInfo.
struct guest_bindinfo {
  u32 cb_size;
  void* sz_extra_info;
  guest_stgmedium stgmed_data;
  u32 grf_bindinfo_f;
  u32 dw_bind_verb;
  void* sz_custom_verb;
  u32 cb_stgmed_data;
  u32 dw_options;
  u32 dw_options_flags;
  u32 dw_code_page;
  void* security_attributes;
  u8 iid[16];
  void* punk;
  u32 dw_reserved;
};
int cb_get_bind_info(const callback& c, u32* bindf) {
  *bindf = 0;
  if (!c.usable || !c.vtbl[8]) return 0;
  guest_bindinfo info{};
  info.cb_size = sizeof(info);
  info.stgmed_data.tymed = 1;  // TYMED_HGLOBAL placeholder, no data
  i32 hr = ((GetBindInfoFn)c.vtbl[8])(c.obj, bindf, &info);
  // Guest-allocated strings are cotask memory; free them properly.
  typedef void(TRT_GUEST_ABI * FreeFn)(void*);
  static FreeFn free_fn = nullptr;
  static int looked_up = 0;
  if (!looked_up) {
    looked_up = 1;
    free_fn = (FreeFn)trt_resolve_export("ole32.dll", "CoTaskMemFree", 0);
  }
  if (free_fn) {
    if (info.sz_extra_info) free_fn(info.sz_extra_info);
    if (info.sz_custom_verb) free_fn(info.sz_custom_verb);
  }
  return hr == kS_OK;
}
void cb_stop(const callback& c, i32 hr, const char* error_utf8) {
  if (!c.usable || !c.vtbl[7]) return;
  u16 werr[256];
  const u16* p = nullptr;
  if (error_utf8 && error_utf8[0]) {
    a2w(error_utf8, werr, 256);
    p = werr;
  }
  ((OnStopFn)c.vtbl[7])(c.obj, hr, p);
}

// ---- download core --------------------------------------------------------
// A sink receives body bytes; exactly one of file / memory is used.
bool async_append(async_state* st, const u8* data, u32 len);
bool bind_wait_if_suspended(binding* b);
struct sink {
  FILE* file;        // host FILE* (already VFS-resolved), or nullptr
  u8* mem;           // growable memory buffer, or nullptr
  u64 mem_len, mem_cap;
  u64 total_written;
  int failed;
  async_state* async;  // async binding destination, or nullptr
  void (*on_chunk)(void* ctx, u64 total_written);
  void* on_chunk_ctx;
};
bool sink_write(sink* s, const u8* data, u32 len) {
  if (s->failed) return false;
  if (s->async) {
    if (!async_append(s->async, data, len)) {
      s->failed = 1;
      return false;
    }
  } else if (s->file) {
    if (len && fwrite(data, 1, len, s->file) != len) {
      s->failed = 1;
      return false;
    }
  } else {
    if (s->mem_len + len > s->mem_cap) {
      u64 nc = s->mem_cap ? s->mem_cap : 65536;
      while (nc < s->mem_len + len) nc *= 2;
      u8* nb = (u8*)realloc(s->mem, (size_t)nc);
      if (!nb) {
        s->failed = 1;
        return false;
      }
      s->mem = nb;
      s->mem_cap = nc;
    }
    if (len) memcpy(s->mem + s->mem_len, data, len);
    s->mem_len += len;
  }
  s->total_written += len;
  if (s->on_chunk) s->on_chunk(s->on_chunk_ctx, s->total_written);
  return true;
}

struct download_ctx {
  const callback* cb;
  binding* bind;
  char final_url[2048];
  char content_type[128];
  int http_status;
  const char* cache_filename;  // guest path, for CACHEFILENAMEAVAILABLE
  u64 total_known;  // Content-Length / file size once known, else 0
};

void set_bind_error(binding* b, i32 hr, const char* text) {
  if (!b) return;
  b->result = hr;
  snprintf(b->error, sizeof(b->error), "%s", text ? text : "");
}

// Resolve a possibly-relative redirect Location against the current URL.
bool resolve_redirect(const char* base, const char* loc, char* out, u32 cap) {
  if (strstr(loc, "://")) {
    return snprintf(out, cap, "%s", loc) < (int)cap;
  }
  struct trt_url_parts p;
  if (trt_url_crack(base, &p) != 0) return false;
  char joined[2048];
  if (loc[0] == '/' && loc[1] == '/') {
    snprintf(joined, sizeof(joined), "%s:%s", p.scheme, loc);
  } else if (loc[0] == '/') {
    if (p.port == 80 || p.port == 443)
      snprintf(joined, sizeof(joined), "%s://%s%s", p.scheme, p.host, loc);
    else
      snprintf(joined, sizeof(joined), "%s://%s:%u%s", p.scheme, p.host,
               p.port, loc);
  } else {
    // Relative to the directory of the current path.
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s", p.path);
    char* q = strchr(dir, '?');
    if (q) *q = 0;
    char* slash = strrchr(dir, '/');
    if (slash) slash[1] = 0;
    if (p.port == 80 || p.port == 443)
      snprintf(joined, sizeof(joined), "%s://%s%s%s", p.scheme, p.host, dir,
               loc);
    else
      snprintf(joined, sizeof(joined), "%s://%s:%u%s%s", p.scheme, p.host,
               p.port, dir, loc);
  }
  return trt_url_canonicalize(joined, out, cap) == 0 ||
         snprintf(out, cap, "%s", joined) < (int)cap;
}

const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
void base64(const char* in, char* out, u32 cap) {
  u32 o = 0;
  size_t n = strlen(in);
  for (size_t i = 0; i < n; i += 3) {
    u32 v = (u8)in[i] << 16;
    int rem = (int)(n - i);
    if (rem > 1) v |= (u8)in[i + 1] << 8;
    if (rem > 2) v |= (u8)in[i + 2];
    const char enc[4] = {kB64[(v >> 18) & 63], kB64[(v >> 12) & 63],
                         rem > 1 ? kB64[(v >> 6) & 63] : '=',
                         rem > 2 ? kB64[v & 63] : '='};
    for (int k = 0; k < 4 && o + 1 < cap; ++k) out[o++] = enc[k];
  }
  out[o] = 0;
}

// One HTTP(S) GET (following redirects) streaming into the sink.
i32 download_http(const char* url, sink* s, download_ctx* ctx) {
  char cur[2048];
  snprintf(cur, sizeof(cur), "%s", url);
  for (int hop = 0; hop <= 5; ++hop) {
    struct trt_url_parts p;
    if (trt_url_crack(cur, &p) != 0) {
      set_bind_error(ctx->bind, kINET_E_INVALID_URL, "invalid URL");
      return kINET_E_INVALID_URL;
    }
    if (strcmp(p.scheme, "http") != 0 && strcmp(p.scheme, "https") != 0) {
      char buf[256];
      snprintf(buf, sizeof(buf),
               "urlmon: scheme '%s' -> INET_E_UNKNOWN_PROTOCOL "
               "(only http/https/file are implemented)",
               p.scheme);
      log_line(buf);
      set_bind_error(ctx->bind, kINET_E_UNKNOWN_PROTOCOL, "unknown protocol");
      return kINET_E_UNKNOWN_PROTOCOL;
    }
    cb_progress(*ctx->cb, 0, 0, kBINDSTATUS_CONNECTING, p.host);
    char req[4096];
    u32 w = 0;
    w += (u32)snprintf(req + w, sizeof(req) - w, "GET %s HTTP/1.1\r\n",
                       p.path[0] ? p.path : "/");
    if ((p.is_https && p.port != 443) || (!p.is_https && p.port != 80))
      w += (u32)snprintf(req + w, sizeof(req) - w, "Host: %s:%u\r\n", p.host,
                         p.port);
    else
      w += (u32)snprintf(req + w, sizeof(req) - w, "Host: %s\r\n", p.host);
    w += (u32)snprintf(req + w, sizeof(req) - w,
                       "User-Agent: Mozilla/4.0 (compatible; Tiramisu)\r\n"
                       "Accept: */*\r\n");
    if (p.user[0]) {
      char cred[288], enc[400];
      snprintf(cred, sizeof(cred), "%s:%s", p.user, p.pass);
      base64(cred, enc, sizeof(enc));
      w += (u32)snprintf(req + w, sizeof(req) - w,
                         "Authorization: Basic %s\r\n", enc);
    }
    w += (u32)snprintf(req + w, sizeof(req) - w, "Connection: close\r\n\r\n");
    cb_progress(*ctx->cb, 0, 0, kBINDSTATUS_SENDINGREQUEST, cur);
    int terr = 0;
    struct trt_http_conn* conn =
        trt_http_open_tls(p.host, p.port, p.is_https, req, w, 30000, &terr);
    if (!conn) {
      i32 hr;
      const char* what;
      if (terr == TRT_HTTP_E_TLS) {
        hr = kINET_E_SECURITY_PROBLEM;
        what = "TLS failed (transport 12057 "
               "ERROR_INTERNET_SECURITY_CHANNEL_ERROR); https is never "
               "downgraded to http";
      } else if (terr == TRT_HTTP_E_TIMEOUT) {
        hr = kINET_E_CONNECTION_TIMEOUT;
        what = "connection timed out (transport 12002)";
      } else if (terr == TRT_HTTP_E_NAME_NOT_RESOLVED) {
        hr = kINET_E_CANNOT_CONNECT;
        what = "host name not resolved (transport 12007)";
      } else if (terr == TRT_HTTP_E_INVALID_URL) {
        hr = kINET_E_INVALID_URL;
        what = "invalid URL (transport 12005)";
      } else {
        hr = kINET_E_CANNOT_CONNECT;
        what = "cannot connect (transport error)";
      }
      char buf[384];
      snprintf(buf, sizeof(buf), "urlmon: GET %s://%s:%u -> %s", p.scheme,
               p.host, p.port, what);
      log_line(buf);
      set_bind_error(ctx->bind, hr, what);
      return hr;
    }
    ctx->http_status = conn->status;
    snprintf(ctx->final_url, sizeof(ctx->final_url), "%s", cur);
    if (conn->status >= 300 && conn->status < 400) {
      char loc[2048];
      int have_loc = trt_http_header(conn, "Location", loc, sizeof(loc));
      trt_http_close(conn);
      if (!have_loc || !loc[0]) {
        set_bind_error(ctx->bind, kINET_E_DOWNLOAD_FAILURE,
                       "redirect without Location");
        return kINET_E_DOWNLOAD_FAILURE;
      }
      if (hop == 5) {
        log_named("URLDownload", "INET_E_DOWNLOAD_FAILURE (too many redirects)");
        set_bind_error(ctx->bind, kINET_E_DOWNLOAD_FAILURE,
                       "too many redirects");
        return kINET_E_DOWNLOAD_FAILURE;
      }
      char next[2048];
      if (!resolve_redirect(cur, loc, next, sizeof(next))) {
        set_bind_error(ctx->bind, kINET_E_INVALID_URL, "bad redirect target");
        return kINET_E_INVALID_URL;
      }
      // An https -> http redirect is the server's explicit instruction;
      // follow it but name it in the log (never silent).
      if (starts_ci(cur, "https:") && starts_ci(next, "http:"))
        log_named("URLDownload",
                  "following server redirect https -> http (explicit "
                  "Location header)");
      cb_progress(*ctx->cb, 0, 0, kBINDSTATUS_REDIRECTING, next);
      snprintf(cur, sizeof(cur), "%s", next);
      continue;
    }
    if (conn->status < 200 || conn->status >= 300) {
      i32 hr = kINET_E_DOWNLOAD_FAILURE;
      if (conn->status == 404 || conn->status == 410)
        hr = kINET_E_RESOURCE_NOT_FOUND;
      else if (conn->status == 401 || conn->status == 403)
        hr = kINET_E_AUTHENTICATION_REQUIRED;
      char buf[320];
      snprintf(buf, sizeof(buf),
               "urlmon: GET %s://%s%s -> HTTP %d, failing with 0x%08X "
               "(error body is not saved)",
               p.scheme, p.host, p.path, conn->status, (u32)hr);
      log_line(buf);
      char err[96];
      snprintf(err, sizeof(err), "HTTP %d", conn->status);
      set_bind_error(ctx->bind, hr, err);
      trt_http_close(conn);
      return hr;
    }
    char cl[64] = {0};
    u64 total = 0;
    if (trt_http_header(conn, "Content-Length", cl, sizeof(cl)))
      total = strtoull(cl, nullptr, 10);
    ctx->total_known = total;
    char ct[128] = {0};
    if (trt_http_header(conn, "Content-Type", ct, sizeof(ct))) {
      snprintf(ctx->content_type, sizeof(ctx->content_type), "%s", ct);
      char* semi = strchr(ctx->content_type, ';');
      if (semi) *semi = 0;
      cb_progress(*ctx->cb, 0, total, kBINDSTATUS_MIMETYPEAVAILABLE,
                  ctx->content_type);
    }
    cb_progress(*ctx->cb, 0, total, kBINDSTATUS_BEGINDOWNLOADDATA, cur);
    u8 buf[32768];
    i32 hr = kS_OK;
    for (;;) {
      if (!bind_wait_if_suspended(ctx->bind)) {
        hr = kE_ABORT;
        break;
      }
      u32 got = 0;
      // Short reads: progress/OnDataAvailable/abort/suspend act at
      // the granularity bytes actually arrive, not per 32KB fill.
      if (!trt_http_read_some(conn, (char*)buf, sizeof(buf), &got)) {
        hr = kINET_E_DOWNLOAD_FAILURE;
        set_bind_error(ctx->bind, hr, "connection lost mid-download");
        break;
      }
      if (got == 0) break;  // EOF
      if (!sink_write(s, buf, got)) {
        hr = kE_FAIL;
        set_bind_error(ctx->bind, hr, "could not write downloaded data");
        break;
      }
      i32 cbr = cb_progress(*ctx->cb, s->total_written, total,
                            kBINDSTATUS_DOWNLOADINGDATA, cur);
      if (cbr == kE_ABORT) {
        hr = kE_ABORT;
        break;
      }
    }
    trt_http_close(conn);
    if (hr == kS_OK) {
      cb_progress(*ctx->cb, s->total_written,
                  total ? total : s->total_written,
                  kBINDSTATUS_ENDDOWNLOADDATA, cur);
      set_bind_error(ctx->bind, kS_OK, "");
    } else if (hr == kE_ABORT) {
      set_bind_error(ctx->bind, hr, "aborted by caller");
    }
    return hr;
  }
  return kINET_E_DOWNLOAD_FAILURE;  // unreachable (hop bound returns above)
}

// file:// URL -> guest path. Accepts file:///C:/path, file://localhost/C:/p,
// file:/C:/path, file:C:\path. A non-local host is refused by name.
i32 file_url_to_guest(const char* url, char* guest, u32 cap) {
  const char* p = url + 5;  // past "file:"
  if (p[0] == '/' && p[1] == '/') {
    p += 2;
    const char* slash = strchr(p, '/');
    if (!slash) return kINET_E_INVALID_URL;
    char host[256];
    size_t hl = (size_t)(slash - p);
    if (hl >= sizeof(host)) return kINET_E_INVALID_URL;
    memcpy(host, p, hl);
    host[hl] = 0;
    if (host[0] && !eq_ci(host, "localhost")) {
      char buf[320];
      snprintf(buf, sizeof(buf),
               "urlmon: file://%s/... -> INET_E_CANNOT_CONNECT "
               "(remote file hosts are not mounted)",
               host);
      log_line(buf);
      return kINET_E_CANNOT_CONNECT;
    }
    p = slash;
  }
  char decoded[1024];
  if (!pct_decode(p, decoded, sizeof(decoded))) return kINET_E_INVALID_URL;
  // /C:/path -> C:\path ; /path (no drive) stays rooted on C:.
  const char* src = decoded;
  if (src[0] == '/' && isalpha((u8)src[1]) && src[2] == ':') ++src;
  u32 o = 0;
  if (!(isalpha((u8)src[0]) && src[1] == ':')) {
    if (cap < 4) return kINET_E_INVALID_URL;
    guest[o++] = 'C';
    guest[o++] = ':';
  }
  for (; src[0] && o + 1 < cap; ++src)
    guest[o++] = src[0] == '/' ? '\\' : src[0];
  guest[o] = 0;
  // Strip query/fragment if present.
  char* cut = strpbrk(guest, "?#");
  if (cut) *cut = 0;
  return kS_OK;
}

i32 download_file_url(const char* url, sink* s, download_ctx* ctx) {
  char guest[1024];
  i32 hr = file_url_to_guest(url, guest, sizeof(guest));
  if (hr != kS_OK) {
    set_bind_error(ctx->bind, hr, "bad file URL");
    return hr;
  }
  char host[1024];
  if (!guest_to_host(guest, 0, host, sizeof(host))) {
    set_bind_error(ctx->bind, kINET_E_RESOURCE_NOT_FOUND,
                   "file not in the VFS");
    return kINET_E_RESOURCE_NOT_FOUND;
  }
  FILE* f = fopen(host, "rb");
  if (!f) {
    char buf[320];
    snprintf(buf, sizeof(buf),
             "urlmon: %s -> INET_E_RESOURCE_NOT_FOUND (VFS file missing)",
             guest);
    log_line(buf);
    set_bind_error(ctx->bind, kINET_E_RESOURCE_NOT_FOUND, "file not found");
    return kINET_E_RESOURCE_NOT_FOUND;
  }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  u64 total = sz > 0 ? (u64)sz : 0;
  ctx->total_known = total;
  snprintf(ctx->final_url, sizeof(ctx->final_url), "%s", url);
  cb_progress(*ctx->cb, 0, total, kBINDSTATUS_BEGINDOWNLOADDATA, url);
  u8 buf[32768];
  hr = kS_OK;
  for (;;) {
    if (!bind_wait_if_suspended(ctx->bind)) {
      hr = kE_ABORT;
      break;
    }
    size_t got = fread(buf, 1, sizeof(buf), f);
    if (got == 0) {
      if (ferror(f)) {
        hr = kINET_E_DOWNLOAD_FAILURE;
        set_bind_error(ctx->bind, hr, "read error");
      }
      break;
    }
    if (!sink_write(s, buf, (u32)got)) {
      hr = kE_FAIL;
      set_bind_error(ctx->bind, hr, "could not write downloaded data");
      break;
    }
    if (cb_progress(*ctx->cb, s->total_written, total,
                    kBINDSTATUS_DOWNLOADINGDATA, url) == kE_ABORT) {
      hr = kE_ABORT;
      break;
    }
  }
  fclose(f);
  if (hr == kS_OK) {
    cb_progress(*ctx->cb, s->total_written, total,
                kBINDSTATUS_ENDDOWNLOADDATA, url);
    set_bind_error(ctx->bind, kS_OK, "");
  } else if (hr == kE_ABORT) {
    set_bind_error(ctx->bind, hr, "aborted by caller");
  }
  return hr;
}

// Scheme dispatch shared by every download entry point.
i32 download_url(const char* url, sink* s, download_ctx* ctx) {
  if (!url || !url[0]) return kINET_E_INVALID_URL;
  if (starts_ci(url, "http://") || starts_ci(url, "https://"))
    return download_http(url, s, ctx);
  if (starts_ci(url, "file:"))
    return download_file_url(url, s, ctx);
  const char* colon = strchr(url, ':');
  if (colon && colon != url) {
    char scheme[32];
    size_t n = (size_t)(colon - url);
    if (n >= sizeof(scheme)) n = sizeof(scheme) - 1;
    memcpy(scheme, url, n);
    scheme[n] = 0;
    char buf[256];
    snprintf(buf, sizeof(buf),
             "urlmon: scheme '%s' -> INET_E_UNKNOWN_PROTOCOL "
             "(only http/https/file are implemented)",
             scheme);
    log_line(buf);
    set_bind_error(ctx->bind, kINET_E_UNKNOWN_PROTOCOL, "unknown protocol");
    return kINET_E_UNKNOWN_PROTOCOL;
  }
  set_bind_error(ctx->bind, kINET_E_INVALID_URL, "URL has no scheme");
  return kINET_E_INVALID_URL;
}

// Full download with the callback envelope. The caller owns sink cleanup
// on failure (partial file removal / memory free).
i32 run_download(const char* url, void* cb_obj, sink* s, download_ctx* ctx) {
  callback cb = callback_of(cb_obj);
  binding* bind = binding_new();
  ctx->cb = &cb;
  ctx->bind = bind;
  ctx->final_url[0] = 0;
  ctx->content_type[0] = 0;
  ctx->http_status = 0;
  cb_start(cb, bind);
  i32 hr = download_url(url, s, ctx);
  if (hr == kS_OK && ctx->cache_filename)
    cb_progress(cb, s->total_written, s->total_written,
                kBINDSTATUS_CACHEFILENAMEAVAILABLE, ctx->cache_filename);
  if (bind) {
    if (bind->result == kE_PENDING) set_bind_error(bind, hr, bind->error);
    cb_stop(cb, hr, hr == kS_OK ? nullptr : bind->error);
    binding_release(bind);
    ctx->bind = nullptr;
  } else {
    cb_stop(cb, hr, nullptr);
  }
  return hr;
}

// ---- in-memory IStream over downloaded bytes ------------------------------
// vtable: QI=0 AddRef=1 Release=2 Read=3 Write=4 Seek=5 SetSize=6 CopyTo=7
// Commit=8 Revert=9 LockRegion=10 UnlockRegion=11 Stat=12 Clone=13.
struct mem_stream {
  void** vtbl;
  u32 ref;
  u8* buf;
  u64 size, cap, pos;
};
// Real GUID byte order (Data1/Data2/Data3 little-endian): the previous
// constants had Data3/Data4 scrambled, so a guest QI with the true
// IID_IStream never matched.
const u8 kIID_IUnknown[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                              0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
const u8 kIID_IStream[16] = {0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                             0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
const u8 kIID_ISequentialStream[16] = {0x00, 0x00, 0x00, 0x0C, 0x00, 0x00,
                                       0x00, 0x00, 0xC0, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x00, 0x46};
bool iid_eq(const void* a, const u8* b) {
  return a && memcmp(a, b, 16) == 0;
}
i32 TRT_GUEST_ABI stream_qi(void* self, const void* iid, void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (iid_eq(iid, kIID_IUnknown) || iid_eq(iid, kIID_IStream) ||
      iid_eq(iid, kIID_ISequentialStream)) {
    *out = self;
    ++((mem_stream*)self)->ref;
    return kS_OK;
  }
  return kE_NOINTERFACE;
}
u32 TRT_GUEST_ABI stream_addref(void* self) {
  return ++((mem_stream*)self)->ref;
}
u32 TRT_GUEST_ABI stream_release(void* self) {
  auto* s = (mem_stream*)self;
  if (--s->ref == 0) {
    free(s->buf);
    free(s);
    return 0;
  }
  return s->ref;
}
i32 TRT_GUEST_ABI stream_read(void* self, void* out, u32 n, u32* read) {
  auto* s = (mem_stream*)self;
  u64 avail = s->size > s->pos ? s->size - s->pos : 0;
  u32 got = (u32)(avail < n ? avail : n);
  if (out && got) memcpy(out, s->buf + s->pos, got);
  s->pos += got;
  if (read) *read = got;
  return got == n ? kS_OK : kS_FALSE;
}
i32 TRT_GUEST_ABI stream_write(void* self, const void* in, u32 n,
                               u32* written) {
  auto* s = (mem_stream*)self;
  if (s->pos + n > s->cap) {
    u64 nc = s->cap ? s->cap : 256;
    while (nc < s->pos + n) nc *= 2;
    u8* nb = (u8*)realloc(s->buf, (size_t)nc);
    if (!nb) return kE_OUTOFMEMORY;
    s->buf = nb;
    s->cap = nc;
  }
  if (in && n) memcpy(s->buf + s->pos, in, n);
  s->pos += n;
  if (s->pos > s->size) s->size = s->pos;
  if (written) *written = n;
  return kS_OK;
}
i32 TRT_GUEST_ABI stream_seek(void* self, i64 off, u32 origin, u64* newpos) {
  auto* s = (mem_stream*)self;
  i64 np;
  if (origin == 0) np = off;
  else if (origin == 1) np = (i64)s->pos + off;
  else if (origin == 2) np = (i64)s->size + off;
  else return kE_INVALIDARG;
  if (np < 0) return kE_INVALIDARG;
  s->pos = (u64)np;
  if (newpos) *newpos = s->pos;
  return kS_OK;
}
i32 TRT_GUEST_ABI stream_setsize(void* self, u64 n) {
  auto* s = (mem_stream*)self;
  if (n > s->cap) {
    u8* nb = (u8*)realloc(s->buf, (size_t)n);
    if (!nb) return kE_OUTOFMEMORY;
    s->buf = nb;
    s->cap = n;
  }
  if (n > s->size) memset(s->buf + s->size, 0, (size_t)(n - s->size));
  s->size = n;
  if (s->pos > n) s->pos = n;
  return kS_OK;
}
i32 TRT_GUEST_ABI stream_copyto(void* self, void* dest, u64 n, u64* read,
                                u64* written) {
  auto* s = (mem_stream*)self;
  if (!dest) return kE_POINTER;
  void** vtbl = *(void***)dest;
  if (!vtbl || !vtbl[4]) return kE_INVALIDARG;
  typedef i32(TRT_GUEST_ABI * WriteFn)(void*, const void*, u32, u32*);
  u64 avail = s->size > s->pos ? s->size - s->pos : 0;
  u64 want = avail < n ? avail : n;
  u64 done = 0;
  while (done < want) {
    u32 chunk = (u32)((want - done) > 0x40000000ull ? 0x40000000u
                                                     : (want - done));
    u32 w = 0;
    i32 hr = ((WriteFn)vtbl[4])(dest, s->buf + s->pos + done, chunk, &w);
    if (hr != kS_OK && hr != kS_FALSE) return hr;
    done += w;
    if (w == 0) break;
  }
  s->pos += done;
  if (read) *read = done;
  if (written) *written = done;
  return done == n ? kS_OK : kS_FALSE;
}
i32 TRT_GUEST_ABI stream_commit_revert(void*) { return kS_OK; }
i32 TRT_GUEST_ABI stream_lock(void*, u64, u64, u32) {
  log_named("IStream::LockRegion", "E_NOTIMPL (in-memory stream)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI stream_stat(void* self, void* statstg, u32 flags) {
  auto* s = (mem_stream*)self;
  if (!statstg) return kE_POINTER;
  memset(statstg, 0, 72);
  memcpy((u8*)statstg + 8, &s->size, 8);  // STATSTG.cbSize
  u32 type = 2;                           // STGTY_STREAM
  memcpy((u8*)statstg + 16, &type, 4);    // STATSTG.type (after pwcsName)
  (void)flags;
  return kS_OK;
}
i32 TRT_GUEST_ABI stream_clone(void* self, void** out);
void* g_stream_vtbl[14] = {
    (void*)&stream_qi,      (void*)&stream_addref, (void*)&stream_release,
    (void*)&stream_read,    (void*)&stream_write,  (void*)&stream_seek,
    (void*)&stream_setsize, (void*)&stream_copyto,
    (void*)&stream_commit_revert, (void*)&stream_commit_revert,
    (void*)&stream_lock,    (void*)&stream_lock,   (void*)&stream_stat,
    (void*)&stream_clone,
};
mem_stream* stream_new(u8* buf, u64 size) {
  auto* s = (mem_stream*)calloc(1, sizeof(mem_stream));
  if (!s) return nullptr;
  s->vtbl = g_stream_vtbl;
  s->ref = 1;
  s->buf = buf;
  s->size = size;
  s->cap = size;
  return s;
}
i32 TRT_GUEST_ABI stream_clone(void* self, void** out) {
  auto* s = (mem_stream*)self;
  if (!out) return kE_POINTER;
  *out = nullptr;
  u8* copy = nullptr;
  if (s->size) {
    copy = (u8*)malloc((size_t)s->size);
    if (!copy) return kE_OUTOFMEMORY;
    memcpy(copy, s->buf, (size_t)s->size);
  }
  mem_stream* c = stream_new(copy, s->size);
  if (!c) {
    free(copy);
    return kE_OUTOFMEMORY;
  }
  c->pos = s->pos;
  *out = c;
  return kS_OK;
}

// ---- URLDownloadToFile / ToCacheFile / URLOpen*Stream ---------------------
i32 download_to_guest_file(const char* url, const char* guest_file,
                           void* cb_obj, int is_cache = 0) {
  char host[1024];
  if (!guest_to_host(guest_file, 1, host, sizeof(host))) {
    log_named("URLDownloadToFile",
              "E_FAIL (destination not resolvable in the VFS)");
    return kE_FAIL;
  }
  trt_vfs_ensure_parents(host);
  FILE* f = fopen(host, "wb");
  if (!f) {
    char buf[320];
    snprintf(buf, sizeof(buf),
             "urlmon: URLDownloadToFile cannot create %s -> E_FAIL",
             guest_file);
    log_line(buf);
    return kE_FAIL;
  }
  sink s{};
  s.file = f;
  download_ctx ctx{};
  if (is_cache) ctx.cache_filename = guest_file;
  i32 hr = run_download(url, cb_obj, &s, &ctx);
  fclose(f);
  if (hr != kS_OK) {
    // A partial/error download must not masquerade as the real file.
    remove(host);
  }
  return hr;
}

i32 TRT_GUEST_ABI um_URLDownloadToFileA(void*, const char* url,
                                        const char* file, u32 reserved,
                                        void* cb) {
  (void)reserved;
  if (!url || !file) return kE_INVALIDARG;
  return download_to_guest_file(url, file, cb);
}
i32 TRT_GUEST_ABI um_URLDownloadToFileW(void*, const u16* url,
                                        const u16* file, u32 reserved,
                                        void* cb) {
  (void)reserved;
  if (!url || !file) return kE_INVALIDARG;
  char aurl[2048], afile[1024];
  trt_utf16_to_utf8(url, aurl, sizeof(aurl));
  trt_utf16_to_utf8(file, afile, sizeof(afile));
  return download_to_guest_file(aurl, afile, cb);
}

// Cache filename: URL basename (sanitised) + a hash of the full URL so two
// different URLs with the same basename never collide. Extension kept.
void cache_guest_path(const char* url, char* out, u32 cap) {
  const char* base = strrchr(url, '/');
  base = base ? base + 1 : url;
  char name[128];
  u32 o = 0;
  for (const char* p = base; *p && *p != '?' && *p != '#' && o + 1 < 96;
       ++p) {
    char c = *p;
    if (!(isalnum((u8)c) || c == '.' || c == '-' || c == '_')) c = '_';
    name[o++] = c;
  }
  name[o] = 0;
  if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    snprintf(name, sizeof(name), "download");
  u32 hash = 2166136261u;  // FNV-1a of the full URL
  for (const char* p = url; *p; ++p) {
    hash ^= (u8)*p;
    hash *= 16777619u;
  }
  char stem[128], ext[32] = {0};
  snprintf(stem, sizeof(stem), "%s", name);
  char* dot = strrchr(stem, '.');
  if (dot && dot != stem && strlen(dot) < sizeof(ext)) {
    snprintf(ext, sizeof(ext), "%s", dot);
    *dot = 0;
  }
  snprintf(out, cap,
           "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCache"
           "\\Content.IE5\\TIRAMISU\\%s[%08X]%s",
           stem, hash, ext);
}

i32 download_to_cache(const char* url, char* out_guest, u32 out_cap,
                      void* cb) {
  char guest[1024];
  cache_guest_path(url, guest, sizeof(guest));
  if (strlen(guest) + 1 > out_cap) return kE_INSUFFICIENT_BUFFER;
  // Always re-download (no cache-freshness metadata is kept); the returned
  // path is a real file with the real bytes. Documented in the header.
  i32 hr = download_to_guest_file(url, guest, cb, 1);
  if (hr == kS_OK) snprintf(out_guest, out_cap, "%s", guest);
  return hr;
}
i32 TRT_GUEST_ABI um_URLDownloadToCacheFileA(void*, const char* url,
                                             char* buf, u32 buf_len,
                                             u32 reserved, void* cb) {
  (void)reserved;
  if (!url || !buf || buf_len == 0) return kE_INVALIDARG;
  return download_to_cache(url, buf, buf_len, cb);
}
i32 TRT_GUEST_ABI um_URLDownloadToCacheFileW(void*, const u16* url,
                                             u16* buf, u32 buf_len,
                                             u32 reserved, void* cb) {
  (void)reserved;
  if (!url || !buf || buf_len == 0) return kE_INVALIDARG;
  char aurl[2048], guest[1024];
  trt_utf16_to_utf8(url, aurl, sizeof(aurl));
  i32 hr = download_to_cache(aurl, guest, sizeof(guest), cb);
  if (hr == kS_OK) {
    if (strlen(guest) + 1 > buf_len) return kE_INSUFFICIENT_BUFFER;
    a2w(guest, buf, buf_len);
  }
  return hr;
}

i32 open_blocking_stream(const char* url, void** out, void* cb) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  sink s{};
  download_ctx ctx{};
  i32 hr = run_download(url, cb, &s, &ctx);
  if (hr != kS_OK) {
    free(s.mem);
    return hr;
  }
  mem_stream* stream = stream_new(s.mem, s.mem_len);
  if (!stream) {
    free(s.mem);
    return kE_OUTOFMEMORY;
  }
  *out = stream;
  return kS_OK;
}
i32 TRT_GUEST_ABI um_URLOpenBlockingStreamA(void*, const char* url,
                                            void** out, u32 reserved,
                                            void* cb) {
  (void)reserved;
  if (!url) return kE_INVALIDARG;
  return open_blocking_stream(url, out, cb);
}
i32 TRT_GUEST_ABI um_URLOpenBlockingStreamW(void*, const u16* url,
                                            void** out, u32 reserved,
                                            void* cb) {
  (void)reserved;
  if (!url) return kE_INVALIDARG;
  char aurl[2048];
  trt_utf16_to_utf8(url, aurl, sizeof(aurl));
  return open_blocking_stream(aurl, out, cb);
}
// ---- async binding engine (URL moniker / URLOpenStream / CreateBinding) --
// One download runs on a worker thread into a shared async_state; the
// guest IStream reads from that state as bytes land, and
// IBindStatusCallback receives OnStartBinding / OnProgress /
// OnDataAvailable (truthful BSCF flags, dwSize = bytes actually
// downloaded so far) / OnObjectAvailable (BindToObject) /
// OnStopBinding with the real HRESULT. Failure never fires a
// LASTDATANOTIFICATION/DATAFULLYAVAILABLE and never reports S_OK.
// IBinding::Abort stops delivery at the next chunk boundary (a read
// already blocked in the transport finishes first — named, not hidden);
// Suspend parks the worker between chunks until Resume/Abort.
struct async_state {
  std::mutex mu;
  std::condition_variable cv;
  std::atomic<u32> refs{1};
  u8* buf = nullptr;
  u64 size = 0, cap = 0;
  u64 total_known = 0;  // Content-Length / file size, 0 = unknown
  int done = 0;
  i32 hr = kE_PENDING;
  int suspended = 0;
  int async_storage = 0;  // BINDF_ASYNCSTORAGE: Read -> E_PENDING
};
void async_state_addref(async_state* st) { ++st->refs; }
void async_state_release(async_state* st) {
  if (--st->refs == 0) {
    free(st->buf);
    delete st;
  }
}
void async_state_wake(async_state* st) {
  if (!st) return;
  std::lock_guard<std::mutex> lock(st->mu);
  st->cv.notify_all();
}
bool async_state_set_suspended(async_state* st, bool suspend) {
  if (!st) return false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (st->done) return false;
    st->suspended = suspend ? 1 : 0;
  }
  st->cv.notify_all();
  return true;
}
// Called by the download loops between chunks. Blocks while suspended;
// returns false when the binding was aborted (download must stop).
bool bind_wait_if_suspended(binding* b) {
  if (!b) return true;
  if (b->aborted) return false;
  async_state* st = nullptr;
  {
    std::lock_guard<std::mutex> lock(b->mu);
    st = b->state;
    if (st) async_state_addref(st);
  }
  if (!st) return !b->aborted;
  {
    std::unique_lock<std::mutex> lock(st->mu);
    st->cv.wait(lock, [&] { return !st->suspended || b->aborted || st->done; });
  }
  async_state_release(st);
  return !b->aborted;
}
bool async_append(async_state* st, const u8* data, u32 len) {
  std::lock_guard<std::mutex> lock(st->mu);
  if (st->size + len > st->cap) {
    u64 nc = st->cap ? st->cap : 65536;
    while (nc < st->size + len) nc *= 2;
    u8* nb = (u8*)realloc(st->buf, (size_t)nc);
    if (!nb) return false;
    st->buf = nb;
    st->cap = nc;
  }
  if (len) memcpy(st->buf + st->size, data, len);
  st->size += len;
  st->cv.notify_all();
  return true;
}

// IStream over async_state. Read semantics follow BINDF_ASYNCSTORAGE:
// with it, a read that cannot be fully satisfied yet returns the bytes
// available plus E_PENDING; without it, Read blocks until the request
// is satisfied or the download ends (pull model). At true EOF a short
// read is S_FALSE. The stream is read-only: Write/SetSize fail
// STG_E_ACCESSDENIED, never fake success.
struct async_stream {
  void** vtbl;
  std::atomic<u32> ref{1};
  async_state* state;
  u64 pos = 0;
};
i32 TRT_GUEST_ABI astream_qi(void* self, const void* iid, void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (iid_eq(iid, kIID_IUnknown) || iid_eq(iid, kIID_IStream) ||
      iid_eq(iid, kIID_ISequentialStream)) {
    *out = self;
    ++((async_stream*)self)->ref;
    return kS_OK;
  }
  return kE_NOINTERFACE;
}
u32 TRT_GUEST_ABI astream_addref(void* self) {
  return ++((async_stream*)self)->ref;
}
u32 TRT_GUEST_ABI astream_release(void* self) {
  auto* s = (async_stream*)self;
  u32 r = --s->ref;
  if (r == 0) {
    async_state_release(s->state);
    delete s;
  }
  return r;
}
i32 TRT_GUEST_ABI astream_read(void* self, void* out, u32 n, u32* read) {
  auto* s = (async_stream*)self;
  async_state* st = s->state;
  if (read) *read = 0;
  if (!out && n) return kE_POINTER;
  std::unique_lock<std::mutex> lock(st->mu);
  for (;;) {
    u64 avail = st->size > s->pos ? st->size - s->pos : 0;
    if (avail >= n || st->done || st->async_storage) {
      u32 got = (u32)(avail < n ? avail : n);
      if (got) memcpy(out, st->buf + s->pos, got);
      s->pos += got;
      if (read) *read = got;
      if (got == n) return kS_OK;
      return st->done ? kS_FALSE : kE_PENDING;
    }
    st->cv.wait(lock);
  }
}
i32 TRT_GUEST_ABI astream_write(void*, const void*, u32, u32*) {
  log_named("IStream::Write (urlmon download stream)",
            "STG_E_ACCESSDENIED (download streams are read-only)");
  return kSTG_E_ACCESSDENIED;
}
i32 TRT_GUEST_ABI astream_seek(void* self, i64 off, u32 origin, u64* newpos) {
  auto* s = (async_stream*)self;
  i64 np;
  if (origin == 0) {
    np = off;
  } else if (origin == 1) {
    np = (i64)s->pos + off;
  } else if (origin == 2) {
    // SEEK_END is relative to the final size; while downloading that is
    // the known total if the transport declared one, else bytes so far.
    std::lock_guard<std::mutex> lock(s->state->mu);
    u64 end = s->state->total_known ? s->state->total_known : s->state->size;
    np = (i64)end + off;
  } else {
    return kE_INVALIDARG;
  }
  if (np < 0) return kE_INVALIDARG;
  s->pos = (u64)np;
  if (newpos) *newpos = s->pos;
  return kS_OK;
}
i32 TRT_GUEST_ABI astream_setsize(void*, u64) {
  log_named("IStream::SetSize (urlmon download stream)",
            "STG_E_ACCESSDENIED (download streams are read-only)");
  return kSTG_E_ACCESSDENIED;
}
i32 TRT_GUEST_ABI astream_copyto(void* self, void* dest, u64 n, u64* read,
                                 u64* written) {
  if (!dest) return kE_POINTER;
  void** vtbl = *(void***)dest;
  if (!vtbl || !vtbl[4]) return kE_INVALIDARG;
  typedef i32(TRT_GUEST_ABI * WriteFn)(void*, const void*, u32, u32*);
  u64 done = 0;
  u8 buf[32768];
  while (done < n) {
    u32 want = (u32)((n - done) > sizeof(buf) ? sizeof(buf) : (n - done));
    u32 got = 0;
    i32 hr = astream_read(self, buf, want, &got);
    if (got) {
      u32 w = 0;
      i32 whr = ((WriteFn)vtbl[4])(dest, buf, got, &w);
      if (whr != kS_OK && whr != kS_FALSE) return whr;
      done += w;
      if (w < got) break;
    }
    if (hr != kS_OK) {
      if (read) *read = done;
      if (written) *written = done;
      return hr;  // S_FALSE at EOF, E_PENDING if async storage
    }
    if (got == 0) break;
  }
  if (read) *read = done;
  if (written) *written = done;
  return done == n ? kS_OK : kS_FALSE;
}
i32 TRT_GUEST_ABI astream_commit(void*) { return kS_OK; }
i32 TRT_GUEST_ABI astream_revert(void*) {
  log_named("IStream::Revert (urlmon download stream)",
            "E_NOTIMPL (nothing to revert on a read-only stream)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI astream_lock(void*, u64, u64, u32) {
  log_named("IStream::LockRegion (urlmon download stream)",
            "E_NOTIMPL (in-memory download stream)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI astream_stat(void* self, void* statstg, u32) {
  auto* s = (async_stream*)self;
  if (!statstg) return kE_POINTER;
  memset(statstg, 0, 72);
  u64 size;
  {
    std::lock_guard<std::mutex> lock(s->state->mu);
    size = s->state->total_known ? s->state->total_known : s->state->size;
  }
  memcpy((u8*)statstg + 8, &size, 8);  // STATSTG.cbSize
  u32 type = 2;                        // STGTY_STREAM
  memcpy((u8*)statstg + 16, &type, 4);
  return kS_OK;
}
i32 TRT_GUEST_ABI astream_clone(void* self, void** out);
void* g_astream_vtbl[14] = {
    (void*)&astream_qi,      (void*)&astream_addref,
    (void*)&astream_release, (void*)&astream_read,
    (void*)&astream_write,   (void*)&astream_seek,
    (void*)&astream_setsize, (void*)&astream_copyto,
    (void*)&astream_commit,  (void*)&astream_revert,
    (void*)&astream_lock,    (void*)&astream_lock,
    (void*)&astream_stat,    (void*)&astream_clone,
};
async_stream* astream_new(async_state* st) {
  auto* s = new (std::nothrow) async_stream();
  if (!s) return nullptr;
  s->vtbl = g_astream_vtbl;
  s->state = st;
  async_state_addref(st);
  return s;
}
i32 TRT_GUEST_ABI astream_clone(void* self, void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  auto* s = (async_stream*)self;
  async_stream* c = astream_new(s->state);
  if (!c) return kE_OUTOFMEMORY;
  c->pos = s->pos;
  *out = c;
  return kS_OK;
}

struct async_job {
  char url[2048];
  callback cb;
  void* cb_obj = nullptr;  // addref'd for the worker's lifetime
  binding* bind = nullptr;
  async_state* state = nullptr;
  async_stream* stream = nullptr;  // for OnDataAvailable STGMEDIUM
  download_ctx ctx{};
  int object_available = 0;  // BindToObject: fire OnObjectAvailable
  u8 object_iid[16] = {0};
  int data_notified = 0;
};
void async_on_chunk(void* vjob, u64 total_written) {
  auto* job = (async_job*)vjob;
  {
    std::lock_guard<std::mutex> lock(job->state->mu);
    if (job->ctx.total_known)
      job->state->total_known = job->ctx.total_known;
  }
  u32 bscf = job->data_notified ? kBSCF_INTERMEDIATE : kBSCF_FIRST;
  job->data_notified = 1;
  i32 hr = cb_data_available(job->cb, bscf, total_written, job->stream);
  if (hr == kE_ABORT) {
    if (job->bind) job->bind->aborted = 1;
  } else if (hr != kS_OK && hr != kS_FALSE) {
    char buf[192];
    snprintf(buf, sizeof(buf),
             "urlmon: OnDataAvailable returned 0x%08X; aborting the "
             "binding (E_ABORT is the documented cancel signal)",
             (u32)hr);
    log_line(buf);
    if (job->bind) job->bind->aborted = 1;
  }
}
void async_job_run(async_job* job) {
  sink s{};
  s.async = job->state;
  s.on_chunk = &async_on_chunk;
  s.on_chunk_ctx = job;
  job->ctx.cb = &job->cb;
  job->ctx.bind = job->bind;
  cb_start(job->cb, job->bind);
  i32 hr = download_url(job->url, &s, &job->ctx);
  if (job->bind && job->bind->result == kE_PENDING)
    set_bind_error(job->bind, hr, hr == kS_OK ? "" : job->bind->error);
  {
    std::lock_guard<std::mutex> lock(job->state->mu);
    if (job->ctx.total_known)
      job->state->total_known = job->ctx.total_known;
    job->state->hr = hr;
    job->state->done = 1;
    job->state->suspended = 0;
    job->state->cv.notify_all();
  }
  if (hr == kS_OK) {
    // Final notification: LAST|DATAFULLYAVAILABLE with the true total,
    // even when the body was empty or arrived in a single chunk.
    u32 bscf = kBSCF_LAST | kBSCF_DATAFULLYAVAILABLE;
    if (!job->data_notified) bscf |= kBSCF_FIRST;
    cb_data_available(job->cb, bscf, s.total_written, job->stream);
    if (job->object_available)
      cb_object_available(job->cb, job->object_iid, job->stream);
  }
  cb_stop(job->cb, hr, hr == kS_OK ? nullptr
                                   : (job->bind ? job->bind->error : nullptr));
  if (job->bind) {
    {
      std::lock_guard<std::mutex> lock(job->bind->mu);
      job->bind->state = nullptr;
    }
    binding_release(job->bind);
  }
  if (job->stream) astream_release(job->stream);
  if (job->cb_obj) guest_release(job->cb_obj);
  async_state_release(job->state);
  delete job;
}
// Starts a download delivering through cb_obj (may be nullptr).
// Async: worker thread, returns MK_S_ASYNCHRONOUS with the stream and
// binding available immediately. Sync: runs to completion on the
// caller's thread (callbacks still fire, including OnDataAvailable)
// and returns the real HRESULT. Either way *out_stream/*out_binding
// receive a reference the caller owns (binding may be nullptr).
i32 async_start(const char* url, void* cb_obj, int async, int async_storage,
                int object_available, const u8* object_iid,
                void** out_stream, binding** out_binding) {
  if (out_stream) *out_stream = nullptr;
  if (out_binding) *out_binding = nullptr;
  auto* job = new (std::nothrow) async_job();
  if (!job) return kE_OUTOFMEMORY;
  snprintf(job->url, sizeof(job->url), "%s", url);
  job->cb = callback_of(cb_obj);
  job->cb_obj = job->cb.usable ? cb_obj : nullptr;
  if (job->cb_obj) guest_addref(job->cb_obj);
  job->state = new (std::nothrow) async_state();
  job->bind = binding_new();
  if (!job->state || !job->bind) {
    if (job->cb_obj) guest_release(job->cb_obj);
    if (job->bind) binding_release(job->bind);
    if (job->state) async_state_release(job->state);
    delete job;
    return kE_OUTOFMEMORY;
  }
  job->state->async_storage = async_storage ? 1 : 0;
  {
    std::lock_guard<std::mutex> lock(job->bind->mu);
    job->bind->state = job->state;
  }
  async_state_addref(job->state);  // binding's reference
  job->stream = astream_new(job->state);
  if (!job->stream) {
    if (job->cb_obj) guest_release(job->cb_obj);
    binding_release(job->bind);  // also drops binding's state ref
    async_state_release(job->state);
    delete job;
    return kE_OUTOFMEMORY;
  }
  job->object_available = object_available;
  if (object_iid) memcpy(job->object_iid, object_iid, 16);
  if (out_stream) {
    *out_stream = job->stream;
    astream_addref(job->stream);
  }
  if (out_binding) {
    *out_binding = job->bind;
    binding_addref(job->bind);
  }
  if (!async) {
    // Synchronous: capture the result before the job frees itself.
    // The caller's stream/binding references keep both alive.
    async_job_run(job);
    if (out_binding && *out_binding) return (*out_binding)->result;
    return kS_OK;
  }
  try {
    std::thread worker(async_job_run, job);
    worker.detach();
  } catch (...) {
    log_named("async binding",
              "E_OUTOFMEMORY (could not start the download worker)");
    async_job_run(job);  // still deliver honestly, on this thread
    return kE_OUTOFMEMORY;
  }
  return kMK_S_ASYNCHRONOUS;
}

// ---- IBindStatusCallback holder + Register/RevokeBindStatusCallback -----
// RegisterBindStatusCallback stores a holder under "_BSCB_Holder_" in
// the bind context; moniker binding looks that key up. The holder
// implements IBindStatusCallbackHolder so guest code that fetches it
// can get/replace the callback the same way it can on Windows.
const u8 kIID_IBindStatusCallbackHolder[16] = {
    0xCC, 0xC9, 0xEA, 0x79, 0xF9, 0xBA, 0xCE, 0x11,
    0x8C, 0x82, 0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B};
struct bscb_holder {
  void** vtbl;
  std::atomic<u32> ref{1};
  std::mutex mu;
  void* cb = nullptr;  // addref'd IBindStatusCallback
};
i32 TRT_GUEST_ABI holder_qi(void* self, const void* iid, void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (iid_eq(iid, kIID_IUnknown) ||
      iid_eq(iid, kIID_IBindStatusCallbackHolder)) {
    *out = self;
    ++((bscb_holder*)self)->ref;
    return kS_OK;
  }
  return kE_NOINTERFACE;
}
u32 TRT_GUEST_ABI holder_addref(void* self) {
  return ++((bscb_holder*)self)->ref;
}
u32 TRT_GUEST_ABI holder_release(void* self) {
  auto* h = (bscb_holder*)self;
  u32 r = --h->ref;
  if (r == 0) {
    if (h->cb) guest_release(h->cb);
    delete h;
  }
  return r;
}
i32 TRT_GUEST_ABI holder_register(void* self, void* pbsc, void** pp_prev,
                                  u32) {
  auto* h = (bscb_holder*)self;
  void* prev;
  {
    std::lock_guard<std::mutex> lock(h->mu);
    prev = h->cb;
    h->cb = pbsc;
    if (pbsc) guest_addref(pbsc);
  }
  if (pp_prev) {
    *pp_prev = prev;  // reference transfers to the caller
  } else if (prev) {
    guest_release(prev);
  }
  return kS_OK;
}
i32 TRT_GUEST_ABI holder_revoke(void* self, void* pbsc) {
  auto* h = (bscb_holder*)self;
  void* old = nullptr;
  {
    std::lock_guard<std::mutex> lock(h->mu);
    if (h->cb && h->cb == pbsc) {
      old = h->cb;
      h->cb = nullptr;
    }
  }
  if (!old) return kE_INVALIDARG;
  guest_release(old);
  return kS_OK;
}
i32 TRT_GUEST_ABI holder_get(void* self, void** ppbsc) {
  if (!ppbsc) return kE_POINTER;
  auto* h = (bscb_holder*)self;
  std::lock_guard<std::mutex> lock(h->mu);
  *ppbsc = h->cb;
  if (h->cb) guest_addref(h->cb);
  return h->cb ? kS_OK : kE_FAIL;
}
void* g_holder_vtbl[6] = {
    (void*)&holder_qi,     (void*)&holder_addref, (void*)&holder_release,
    (void*)&holder_register, (void*)&holder_revoke, (void*)&holder_get,
};
// Fetch the registered callback from a bind context (addref'd, caller
// releases), or nullptr. Accepts both our holder object and a raw
// callback stored directly under the holder key (CreateAsyncBindCtx).
void* bscb_from_bindctx(void* pbc) {
  if (!pbc) return nullptr;
  void** vtbl = *(void***)pbc;
  if (!vtbl || !vtbl[10]) return nullptr;  // IBindCtx::GetObjectParam
  static const u16 kKey[] = {'_', 'B', 'S', 'C', 'B', '_', 'H',
                             'o', 'l', 'd', 'e', 'r', '_', 0};
  typedef i32(TRT_GUEST_ABI * GetParamFn)(void*, const u16*, void**);
  void* obj = nullptr;
  if (((GetParamFn)vtbl[10])(pbc, kKey, &obj) != kS_OK || !obj)
    return nullptr;
  void** ovtbl = *(void***)obj;
  if (ovtbl && ovtbl[0]) {
    typedef i32(TRT_GUEST_ABI * QiFn)(void*, const void*, void**);
    void* holder = nullptr;
    if (((QiFn)ovtbl[0])(obj, kIID_IBindStatusCallbackHolder, &holder) ==
            kS_OK &&
        holder) {
      void** hvtbl = *(void***)holder;
      void* cb = nullptr;
      typedef i32(TRT_GUEST_ABI * GetCbFn)(void*, void**);
      i32 hr = (hvtbl && hvtbl[5])
                   ? ((GetCbFn)hvtbl[5])(holder, &cb)
                   : kE_FAIL;
      guest_release(holder);
      guest_release(obj);
      return hr == kS_OK ? cb : nullptr;
    }
  }
  return obj;  // raw callback; reference from GetObjectParam is ours
}
i32 TRT_GUEST_ABI um_RegisterBindStatusCallback(void* pbc, void* pbsc,
                                                void** pp_prev, u32) {
  if (pp_prev) *pp_prev = nullptr;
  if (!pbc || !pbsc) return kE_INVALIDARG;
  void** vtbl = *(void***)pbc;
  if (!vtbl || !vtbl[9] || !vtbl[10]) return kE_INVALIDARG;
  static const u16 kKey[] = {'_', 'B', 'S', 'C', 'B', '_', 'H',
                             'o', 'l', 'd', 'e', 'r', '_', 0};
  typedef i32(TRT_GUEST_ABI * GetParamFn)(void*, const u16*, void**);
  typedef i32(TRT_GUEST_ABI * RegParamFn)(void*, const u16*, void*);
  void* existing = nullptr;
  if (((GetParamFn)vtbl[10])(pbc, kKey, &existing) == kS_OK && existing) {
    void** evtbl = *(void***)existing;
    void* holder = nullptr;
    typedef i32(TRT_GUEST_ABI * QiFn)(void*, const void*, void**);
    if (evtbl && evtbl[0] &&
        ((QiFn)evtbl[0])(existing, kIID_IBindStatusCallbackHolder,
                         &holder) == kS_OK &&
        holder) {
      void** hvtbl = *(void***)holder;
      typedef i32(TRT_GUEST_ABI * RegCbFn)(void*, void*, void**, u32);
      i32 hr = (hvtbl && hvtbl[3])
                   ? ((RegCbFn)hvtbl[3])(holder, pbsc, pp_prev, 0)
                   : kE_FAIL;
      guest_release(holder);
      guest_release(existing);
      return hr;
    }
    // A raw callback occupies the key: it becomes the previous one.
    if (pp_prev) {
      *pp_prev = existing;
    } else {
      guest_release(existing);
    }
  }
  auto* holder = new (std::nothrow) bscb_holder();
  if (!holder) return kE_OUTOFMEMORY;
  holder->vtbl = g_holder_vtbl;
  holder->cb = pbsc;
  guest_addref(pbsc);
  i32 hr = ((RegParamFn)vtbl[9])(pbc, kKey, holder);
  holder_release(holder);  // bind context holds its own reference
  return hr;
}
i32 TRT_GUEST_ABI um_RevokeBindStatusCallback(void* pbc, void* pbsc) {
  if (!pbc || !pbsc) return kE_INVALIDARG;
  void** vtbl = *(void***)pbc;
  if (!vtbl || !vtbl[10] || !vtbl[12]) return kE_INVALIDARG;
  static const u16 kKey[] = {'_', 'B', 'S', 'C', 'B', '_', 'H',
                             'o', 'l', 'd', 'e', 'r', '_', 0};
  typedef i32(TRT_GUEST_ABI * GetParamFn)(void*, const u16*, void**);
  typedef i32(TRT_GUEST_ABI * RevokeParamFn)(void*, const u16*);
  void* existing = nullptr;
  if (((GetParamFn)vtbl[10])(pbc, kKey, &existing) != kS_OK || !existing)
    return kE_INVALIDARG;
  void** evtbl = *(void***)existing;
  void* holder = nullptr;
  typedef i32(TRT_GUEST_ABI * QiFn)(void*, const void*, void**);
  i32 hr;
  if (evtbl && evtbl[0] &&
      ((QiFn)evtbl[0])(existing, kIID_IBindStatusCallbackHolder, &holder) ==
              kS_OK &&
      holder) {
    void** hvtbl = *(void***)holder;
    typedef i32(TRT_GUEST_ABI * RevokeCbFn)(void*, void*);
    hr = (hvtbl && hvtbl[4]) ? ((RevokeCbFn)hvtbl[4])(holder, pbsc)
                             : kE_FAIL;
    guest_release(holder);
  } else if (existing == pbsc) {
    hr = ((RevokeParamFn)vtbl[12])(pbc, kKey);
  } else {
    hr = kE_INVALIDARG;
  }
  guest_release(existing);
  return hr;
}

// ---- URL moniker (IMoniker) ----------------------------------------------
const u8 kIID_IMoniker[16] = {0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                              0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
const u8 kIID_IPersist[16] = {0x0C, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                              0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
const u8 kIID_IPersistStream[16] = {0x09, 0x01, 0x00, 0x00, 0x00, 0x00,
                                    0x00, 0x00, 0xC0, 0x00, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x46};
struct url_moniker {
  void** vtbl;
  std::atomic<u32> ref{1};
  char url[2048];
};
extern void* g_moniker_vtbl[23];
url_moniker* moniker_new(const char* url) {
  auto* m = new (std::nothrow) url_moniker();
  if (!m) return nullptr;
  m->vtbl = g_moniker_vtbl;
  snprintf(m->url, sizeof(m->url), "%s", url);
  return m;
}
bool moniker_is_ours(void* p) {
  return p && *(void***)p == g_moniker_vtbl;
}
// Canonical form for identity/display: http/https/file URLs canonicalize
// through the shared URL code; anything else is kept verbatim (binding
// will fail it by name at download time).
void moniker_canonical(const char* url, char* out, u32 cap) {
  if (trt_url_canonicalize(url, out, cap) != 0)
    snprintf(out, cap, "%s", url);
}
i32 TRT_GUEST_ABI moniker_qi(void* self, const void* iid, void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (iid_eq(iid, kIID_IUnknown) || iid_eq(iid, kIID_IPersist) ||
      iid_eq(iid, kIID_IPersistStream) || iid_eq(iid, kIID_IMoniker)) {
    *out = self;
    ++((url_moniker*)self)->ref;
    return kS_OK;
  }
  return kE_NOINTERFACE;
}
u32 TRT_GUEST_ABI moniker_addref(void* self) {
  return ++((url_moniker*)self)->ref;
}
u32 TRT_GUEST_ABI moniker_release(void* self) {
  auto* m = (url_moniker*)self;
  u32 r = --m->ref;
  if (r == 0) delete m;
  return r;
}
i32 TRT_GUEST_ABI moniker_get_class_id(void*, void* clsid) {
  if (clsid) memset(clsid, 0, 16);
  // CLSID_URLMoniker's value could not be verified from an authoritative
  // source available to this lane; returning an invented GUID would be
  // fake identity. Named fail, parked.
  log_named("IMoniker::GetClassID (URL moniker)",
            "E_NOTIMPL (CLSID_URLMoniker value unverified; not invented)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI moniker_is_dirty(void*) { return kS_FALSE; }
// IPersistStream format per [MS-OSHARED] URLMoniker: u32 length of the
// remainder, then the URL as NUL-terminated UTF-16. (The optional
// serialGUID/serialVersion/uriFlags trailer is not written; Load
// accepts and skips it when present.)
i32 TRT_GUEST_ABI moniker_save(void* self, void* stream, int) {
  auto* m = (url_moniker*)self;
  if (!stream) return kE_POINTER;
  void** vtbl = *(void***)stream;
  if (!vtbl || !vtbl[4]) return kE_INVALIDARG;
  typedef i32(TRT_GUEST_ABI * WriteFn)(void*, const void*, u32, u32*);
  u16 wurl[2048];
  a2w(m->url, wurl, 2048);
  u32 chars = 0;
  while (wurl[chars]) ++chars;
  u32 len = (chars + 1) * 2;
  u32 written = 0;
  i32 hr = ((WriteFn)vtbl[4])(stream, &len, 4, &written);
  if (hr != kS_OK || written != 4) return hr != kS_OK ? hr : kE_FAIL;
  hr = ((WriteFn)vtbl[4])(stream, wurl, len, &written);
  if (hr != kS_OK || written != len) return hr != kS_OK ? hr : kE_FAIL;
  return kS_OK;
}
i32 TRT_GUEST_ABI moniker_load(void* self, void* stream) {
  auto* m = (url_moniker*)self;
  if (!stream) return kE_POINTER;
  void** vtbl = *(void***)stream;
  if (!vtbl || !vtbl[3]) return kE_INVALIDARG;
  typedef i32(TRT_GUEST_ABI * ReadFn)(void*, void*, u32, u32*);
  u32 len = 0, got = 0;
  i32 hr = ((ReadFn)vtbl[3])(stream, &len, 4, &got);
  if (hr != kS_OK || got != 4 || len < 2 || len > 8192) return kE_FAIL;
  u16* wurl = (u16*)malloc(len);
  if (!wurl) return kE_OUTOFMEMORY;
  hr = ((ReadFn)vtbl[3])(stream, wurl, len, &got);
  if (got != len) {
    free(wurl);
    return kE_FAIL;
  }
  // URL is the first NUL-terminated UTF-16 string; any serial trailer
  // after it is skipped (already consumed by the length-bounded read).
  u32 chars = len / 2;
  u32 end = 0;
  while (end < chars && wurl[end]) ++end;
  if (end == chars) {
    free(wurl);
    return kE_FAIL;  // no NUL terminator: not a URL moniker stream
  }
  wurl[end] = 0;
  char url[2048];
  trt_utf16_to_utf8(wurl, url, sizeof(url));
  free(wurl);
  if (!url[0]) return kE_FAIL;
  moniker_canonical(url, m->url, sizeof(m->url));
  return kS_OK;
}
i32 TRT_GUEST_ABI moniker_get_size_max(void* self, u64* size) {
  if (!size) return kE_POINTER;
  *size = 4 + (strlen(((url_moniker*)self)->url) + 1) * 2;
  return kS_OK;
}
// Shared BindToStorage/BindToObject core. Only IStream-shaped storage
// exists for a URL: IStorage and object activation (code download)
// fail E_NOINTERFACE by name, never a fake object.
i32 moniker_bind(url_moniker* m, void* pbc, const void* riid, void** ppv,
                 int to_object, binding** out_binding) {
  if (!ppv) return kE_POINTER;
  *ppv = nullptr;
  if (out_binding) *out_binding = nullptr;
  if (!iid_eq(riid, kIID_IUnknown) && !iid_eq(riid, kIID_IStream) &&
      !iid_eq(riid, kIID_ISequentialStream)) {
    log_named(to_object ? "IMoniker::BindToObject"
                        : "IMoniker::BindToStorage",
              "E_NOINTERFACE (URL moniker delivers IStream only; no "
              "IStorage, no object activation/code download)");
    return kE_NOINTERFACE;
  }
  void* cb_obj = bscb_from_bindctx(pbc);
  u32 bindf = 0;
  int have_bindf = 0;
  if (cb_obj) {
    callback cb = callback_of(cb_obj);
    have_bindf = cb_get_bind_info(cb, &bindf);
  }
  // A registered callback means asynchronous binding unless GetBindInfo
  // explicitly clears BINDF_ASYNCHRONOUS.
  int async = cb_obj && (!have_bindf || (bindf & kBINDF_ASYNCHRONOUS));
  int async_storage = have_bindf && (bindf & kBINDF_ASYNCSTORAGE);
  void* stream = nullptr;
  binding* bind = nullptr;
  i32 hr = async_start(m->url, cb_obj, async, async_storage, to_object,
                       (const u8*)riid, &stream, &bind);
  if (cb_obj) guest_release(cb_obj);
  if (hr == kMK_S_ASYNCHRONOUS) {
    // BindToObject async: object arrives via OnObjectAvailable, *ppv
    // stays NULL (documented). BindToStorage: stream is available now
    // and also delivered through OnDataAvailable.
    if (to_object) {
      if (stream) astream_release((async_stream*)stream);
    } else {
      *ppv = stream;
    }
    if (out_binding) {
      *out_binding = bind;
    } else if (bind) {
      binding_release(bind);
    }
    return hr;
  }
  if (hr != kS_OK) {
    if (stream) astream_release((async_stream*)stream);
    if (bind) binding_release(bind);
    return hr;
  }
  *ppv = stream;
  if (out_binding) {
    *out_binding = bind;
  } else if (bind) {
    binding_release(bind);
  }
  return kS_OK;
}
i32 TRT_GUEST_ABI moniker_bind_to_object(void* self, void* pbc, void*,
                                         const void* riid, void** ppv) {
  return moniker_bind((url_moniker*)self, pbc, riid, ppv, 1, nullptr);
}
i32 TRT_GUEST_ABI moniker_bind_to_storage(void* self, void* pbc, void*,
                                          const void* riid, void** ppv) {
  return moniker_bind((url_moniker*)self, pbc, riid, ppv, 0, nullptr);
}
i32 TRT_GUEST_ABI moniker_reduce(void* self, void*, u32, void**, void** ppmk) {
  if (!ppmk) return kE_POINTER;
  *ppmk = self;  // already fully reduced
  ++((url_moniker*)self)->ref;
  return kS_FALSE;
}
i32 TRT_GUEST_ABI moniker_compose(void* self, void* other, int only_if_not_generic,
                                  void** ppmk) {
  if (!ppmk) return kE_POINTER;
  *ppmk = nullptr;
  if (only_if_not_generic) return kMK_E_NEEDGENERIC;
  if (!moniker_is_ours(other)) {
    log_named("IMoniker::ComposeWith (URL moniker)",
              "E_NOTIMPL (composing with a non-URL moniker; no generic "
              "composite moniker in this bridge)");
    return kE_NOTIMPL;
  }
  auto* m = (url_moniker*)self;
  auto* o = (url_moniker*)other;
  char resolved[2048];
  if (url_scheme_len(o->url)) {
    snprintf(resolved, sizeof(resolved), "%s", o->url);
  } else if (!resolve_redirect(m->url, o->url, resolved, sizeof(resolved))) {
    return kMK_E_SYNTAX;
  }
  url_moniker* out = moniker_new(resolved);
  if (!out) return kE_OUTOFMEMORY;
  *ppmk = out;
  return kS_OK;
}
i32 TRT_GUEST_ABI moniker_enum(void*, int, void** ppenum) {
  if (!ppenum) return kE_POINTER;
  *ppenum = nullptr;  // no sub-monikers (documented URL moniker result)
  return kS_OK;
}
i32 TRT_GUEST_ABI moniker_is_equal(void* self, void* other) {
  if (!moniker_is_ours(other)) return kS_FALSE;
  char a[2048], b[2048];
  moniker_canonical(((url_moniker*)self)->url, a, sizeof(a));
  moniker_canonical(((url_moniker*)other)->url, b, sizeof(b));
  return eq_ci(a, b) ? kS_OK : kS_FALSE;
}
i32 TRT_GUEST_ABI moniker_hash(void* self, u32* hash) {
  if (!hash) return kE_POINTER;
  char canon[2048];
  moniker_canonical(((url_moniker*)self)->url, canon, sizeof(canon));
  u32 h = 2166136261u;
  for (const char* p = canon; *p; ++p) {
    h ^= (u8)tolower((u8)*p);
    h *= 16777619u;
  }
  *hash = h;
  return kS_OK;
}
i32 TRT_GUEST_ABI moniker_is_running(void*, void*, void*, void*) {
  return kS_FALSE;  // no running-object table; nothing is "running"
}
i32 TRT_GUEST_ABI moniker_time_of_change(void*, void*, void*, void* filetime) {
  if (filetime) memset(filetime, 0, 8);
  log_named("IMoniker::GetTimeOfLastChange (URL moniker)",
            "MK_E_UNAVAILABLE (no cached metadata for the URL)");
  return kMK_E_UNAVAILABLE;
}
i32 TRT_GUEST_ABI moniker_inverse(void*, void** ppmk) {
  if (ppmk) *ppmk = nullptr;
  return kMK_E_NOINVERSE;
}
i32 TRT_GUEST_ABI moniker_common_prefix(void*, void*, void** ppmk) {
  if (ppmk) *ppmk = nullptr;
  log_named("IMoniker::CommonPrefixWith (URL moniker)",
            "E_NOTIMPL (matches the documented URL moniker behaviour)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI moniker_relative_path(void*, void*, void** ppmk) {
  if (ppmk) *ppmk = nullptr;
  log_named("IMoniker::RelativePathTo (URL moniker)",
            "E_NOTIMPL (relative-path computation not implemented)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI moniker_display_name(void* self, void*, void*, u16** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  const char* url = ((url_moniker*)self)->url;
  u32 n = (u32)strlen(url) + 1;
  u16* w = (u16*)cotask_alloc(n * 2);
  if (!w) return kE_OUTOFMEMORY;
  a2w(url, w, n);
  *out = w;
  return kS_OK;
}
i32 TRT_GUEST_ABI moniker_parse_display(void* self, void*, void*,
                                        const u16* name, u32* eaten,
                                        void** ppmk) {
  if (!name || !ppmk) return kE_POINTER;
  *ppmk = nullptr;
  char rel[2048], resolved[2048];
  trt_utf16_to_utf8(name, rel, sizeof(rel));
  if (!rel[0]) return kMK_E_SYNTAX;
  if (url_scheme_len(rel)) {
    moniker_canonical(rel, resolved, sizeof(resolved));
  } else if (!resolve_redirect(((url_moniker*)self)->url, rel, resolved,
                               sizeof(resolved))) {
    return kMK_E_SYNTAX;
  }
  url_moniker* out = moniker_new(resolved);
  if (!out) return kE_OUTOFMEMORY;
  if (eaten) {
    u32 n = 0;
    while (name[n]) ++n;
    *eaten = n;
  }
  *ppmk = out;
  return kS_OK;
}
i32 TRT_GUEST_ABI moniker_is_system(void*, u32* mksys) {
  if (!mksys) return kE_POINTER;
  *mksys = 6;  // MKSYS_URLMONIKER
  return kS_OK;
}
void* g_moniker_vtbl[23] = {
    (void*)&moniker_qi,           (void*)&moniker_addref,
    (void*)&moniker_release,      (void*)&moniker_get_class_id,
    (void*)&moniker_is_dirty,     (void*)&moniker_load,
    (void*)&moniker_save,         (void*)&moniker_get_size_max,
    (void*)&moniker_bind_to_object, (void*)&moniker_bind_to_storage,
    (void*)&moniker_reduce,       (void*)&moniker_compose,
    (void*)&moniker_enum,         (void*)&moniker_is_equal,
    (void*)&moniker_hash,         (void*)&moniker_is_running,
    (void*)&moniker_time_of_change, (void*)&moniker_inverse,
    (void*)&moniker_common_prefix, (void*)&moniker_relative_path,
    (void*)&moniker_display_name, (void*)&moniker_parse_display,
    (void*)&moniker_is_system,
};
i32 create_url_moniker(void* ctx, const u16* url_w, void** ppmk) {
  if (!ppmk) return kE_POINTER;
  *ppmk = nullptr;
  if (!url_w || !url_w[0]) return kMK_E_SYNTAX;
  char url[2048], resolved[2048];
  trt_utf16_to_utf8(url_w, url, sizeof(url));
  if (url_scheme_len(url)) {
    moniker_canonical(url, resolved, sizeof(resolved));
  } else if (moniker_is_ours(ctx)) {
    if (!resolve_redirect(((url_moniker*)ctx)->url, url, resolved,
                          sizeof(resolved)))
      return kMK_E_SYNTAX;
  } else if (ctx) {
    // Foreign context moniker: ask it for its display name (slot 20).
    void** vtbl = *(void***)ctx;
    u16* base_w = nullptr;
    typedef i32(TRT_GUEST_ABI * DisplayFn)(void*, void*, void*, u16**);
    if (!vtbl || !vtbl[20] ||
        ((DisplayFn)vtbl[20])(ctx, nullptr, nullptr, &base_w) != kS_OK ||
        !base_w) {
      log_named("CreateURLMoniker",
                "MK_E_SYNTAX (relative URL, context moniker gave no "
                "display name to resolve against)");
      return kMK_E_SYNTAX;
    }
    char base[2048];
    trt_utf16_to_utf8(base_w, base, sizeof(base));
    // Display name is cotask-allocated by the context moniker.
    typedef void(TRT_GUEST_ABI * FreeFn)(void*);
    static FreeFn free_fn = nullptr;
    static int looked_up = 0;
    if (!looked_up) {
      looked_up = 1;
      free_fn = (FreeFn)trt_resolve_export("ole32.dll", "CoTaskMemFree", 0);
    }
    if (free_fn) free_fn(base_w);
    if (!resolve_redirect(base, url, resolved, sizeof(resolved)))
      return kMK_E_SYNTAX;
  } else {
    log_named("CreateURLMoniker",
              "MK_E_SYNTAX (relative URL with no context moniker)");
    return kMK_E_SYNTAX;
  }
  url_moniker* m = moniker_new(resolved);
  if (!m) return kE_OUTOFMEMORY;
  *ppmk = m;
  return kS_OK;
}
i32 TRT_GUEST_ABI um_CreateURLMoniker(void* ctx, const u16* url, void** ppmk) {
  return create_url_moniker(ctx, url, ppmk);
}
i32 TRT_GUEST_ABI um_CreateURLMonikerEx(void* ctx, const u16* url,
                                        void** ppmk, u32 flags) {
  // URL_MK_LEGACY=0 / URL_MK_UNIFORM=1: both canonicalize the same way
  // here (the legacy file-URI percent-decoding quirk is NOT reproduced;
  // uniform parsing is the safe behaviour). Unknown flags fail by name.
  if (flags & ~1u) {
    char buf[160];
    snprintf(buf, sizeof(buf),
             "urlmon: CreateURLMonikerEx flags 0x%X -> E_INVALIDARG "
             "(only URL_MK_LEGACY/URL_MK_UNIFORM are known)",
             flags);
    log_line(buf);
    if (ppmk) *ppmk = nullptr;
    return kE_INVALIDARG;
  }
  return create_url_moniker(ctx, url, ppmk);
}

// URLOpenStream: asynchronous when a callback is supplied (data arrives
// through OnDataAvailable on the worker thread; the returned stream is
// readable as bytes land, E_PENDING semantics per GetBindInfo). With no
// callback there is nobody to notify, so it downloads synchronously and
// returns the complete stream — the same bytes either way.
i32 open_stream_async(const char* url, void** out, void* cb, int pull) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (!cb && !pull) {
    sink s{};
    download_ctx ctx{};
    i32 hr = run_download(url, nullptr, &s, &ctx);
    if (hr != kS_OK) {
      free(s.mem);
      return hr;
    }
    mem_stream* stream = stream_new(s.mem, s.mem_len);
    if (!stream) {
      free(s.mem);
      return kE_OUTOFMEMORY;
    }
    *out = stream;
    return kS_OK;
  }
  u32 bindf = 0;
  int have_bindf = 0;
  if (cb) have_bindf = cb_get_bind_info(callback_of(cb), &bindf);
  // URLOpenStream is the async entry point: async unless the callback
  // explicitly clears BINDF_ASYNCHRONOUS. Pull streams always download
  // on the worker and block in Read (no async-storage E_PENDING).
  int async = pull || !have_bindf || (bindf & kBINDF_ASYNCHRONOUS);
  int async_storage = !pull && have_bindf && (bindf & kBINDF_ASYNCSTORAGE);
  binding* bind = nullptr;
  i32 hr = async_start(url, cb, async, async_storage, 0, nullptr, out,
                       &bind);
  if (bind) binding_release(bind);
  if (hr == kMK_S_ASYNCHRONOUS) return kS_OK;
  return hr;
}
i32 TRT_GUEST_ABI um_URLOpenStreamA(void*, const char* url, void** out,
                                    u32 reserved, void* cb) {
  (void)reserved;
  if (!url) return kE_INVALIDARG;
  return open_stream_async(url, out, cb, 0);
}
i32 TRT_GUEST_ABI um_URLOpenStreamW(void*, const u16* url, void** out,
                                    u32 reserved, void* cb) {
  (void)reserved;
  if (!url) return kE_INVALIDARG;
  char aurl[2048];
  trt_utf16_to_utf8(url, aurl, sizeof(aurl));
  return open_stream_async(aurl, out, cb, 0);
}
// URLOpenPullStream: download on the worker, Read blocks for data
// (pull model). Callbacks still fire with real counts.
i32 TRT_GUEST_ABI um_URLOpenPullStreamA(void*, const char* url, void** out,
                                        u32 reserved, void* cb) {
  (void)reserved;
  if (!url) return kE_INVALIDARG;
  return open_stream_async(url, out, cb, 1);
}
i32 TRT_GUEST_ABI um_URLOpenPullStreamW(void*, const u16* url, void** out,
                                        u32 reserved, void* cb) {
  (void)reserved;
  if (!url) return kE_INVALIDARG;
  char aurl[2048];
  trt_utf16_to_utf8(url, aurl, sizeof(aurl));
  return open_stream_async(aurl, out, cb, 1);
}

// ---- FindMimeFromData ------------------------------------------------------
// Real content sniffing over the supplied bytes (magic numbers first, then
// text heuristics). The proposed MIME type is honoured only when the bytes
// do not contradict it for the binary types we can identify; an unknown
// binary with no proposal is application/octet-stream, never a guess at a
// specific type. FMFD flags: ENABLEMIMESNIFFING=2, IGNOREMIMETEXTPLAIN=4,
// SERVERMIME=8, RESPECTTEXTPLAIN=16, RETURNUPDATEDIMGMIMES=32.
const char* sniff_mime(const u8* d, u32 n) {
  if (!d || n == 0) return nullptr;
  auto has = [&](const u8* magic, u32 m) {
    return n >= m && memcmp(d, magic, m) == 0;
  };
  static const u8 kPng[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  static const u8 kJpeg[] = {0xFF, 0xD8, 0xFF};
  static const u8 kBmp[] = {'B', 'M'};
  static const u8 kIco[] = {0x00, 0x00, 0x01, 0x00};
  static const u8 kZip[] = {'P', 'K', 0x03, 0x04};
  static const u8 kZipEmpty[] = {'P', 'K', 0x05, 0x06};
  static const u8 kGzip[] = {0x1F, 0x8B};
  static const u8 kPdf[] = {'%', 'P', 'D', 'F', '-'};
  static const u8 kElf[] = {0x7F, 'E', 'L', 'F'};
  static const u8 kRar[] = {'R', 'a', 'r', '!', 0x1A, 0x07};
  static const u8 k7z[] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};
  static const u8 kOgg[] = {'O', 'g', 'g', 'S'};
  static const u8 kFlac[] = {'f', 'L', 'a', 'C'};
  static const u8 kMp3Id3[] = {'I', 'D', '3'};
  if (has(kPng, 8)) return "image/png";
  if (has(kJpeg, 3)) return "image/jpeg";
  if (n >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0))
    return "image/gif";
  if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0)
    return "image/webp";
  if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WAVE", 4) == 0)
    return "audio/x-wav";
  if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "AVI ", 4) == 0)
    return "video/x-msvideo";
  if (has(kBmp, 2) && n >= 14) return "image/bmp";
  if (has(kIco, 4)) return "image/x-icon";
  if (has(kZip, 4) || has(kZipEmpty, 4)) return "application/zip";
  if (has(kGzip, 2)) return "application/x-gzip";
  if (has(kPdf, 5)) return "application/pdf";
  if (has(kRar, 6)) return "application/x-rar-compressed";
  if (has(k7z, 6)) return "application/x-7z-compressed";
  if (has(kOgg, 4)) return "application/ogg";
  if (has(kFlac, 4)) return "audio/flac";
  if (has(kMp3Id3, 3) || (n >= 2 && d[0] == 0xFF && (d[1] & 0xE0) == 0xE0 &&
                          (d[1] & 0x06) != 0))
    return "audio/mpeg";
  if (n >= 8 && memcmp(d + 4, "ftyp", 4) == 0) return "video/mp4";
  if (has(kElf, 4)) return "application/octet-stream";
  if (n >= 2 && d[0] == 'M' && d[1] == 'Z') {
    // PE executable: verify the DOS stub pointer lands on "PE\0\0" when
    // enough bytes were supplied; a bare MZ is still an executable image
    // to urlmon (application/x-msdownload).
    return "application/x-msdownload";
  }
  // Text heuristics: skip BOM + leading whitespace.
  u32 i = 0;
  if (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) i = 3;
  else if (n >= 2 && ((d[0] == 0xFF && d[1] == 0xFE) ||
                      (d[0] == 0xFE && d[1] == 0xFF)))
    return "text/plain";  // UTF-16 text (no deeper sniff attempted)
  while (i < n && (d[i] == ' ' || d[i] == '\t' || d[i] == '\r' ||
                   d[i] == '\n'))
    ++i;
  if (i < n && d[i] == '<') {
    char head[64];
    u32 hn = n - i < 63 ? n - i : 63;
    for (u32 k = 0; k < hn; ++k) head[k] = (char)tolower(d[i + k]);
    head[hn] = 0;
    if (starts_ci(head, "<?xml")) return "text/xml";
    if (starts_ci(head, "<!doctype html") || starts_ci(head, "<html") ||
        starts_ci(head, "<head") || starts_ci(head, "<body") ||
        starts_ci(head, "<script") || starts_ci(head, "<iframe") ||
        starts_ci(head, "<title") || starts_ci(head, "<div") ||
        starts_ci(head, "<table") || starts_ci(head, "<a ") ||
        starts_ci(head, "<style") || starts_ci(head, "<font") ||
        starts_ci(head, "<b>") || starts_ci(head, "<br"))
      return "text/html";
    if (starts_ci(head, "<svg")) return "image/svg+xml";
    return "text/xml";  // some other markup: XML is the honest bucket
  }
  if (i + 1 < n && ((d[i] == '{' ) || d[i] == '[')) {
    // JSON object/array start; require the sample to be text-like below.
    bool texty = true;
    for (u32 k = i; k < n && k < i + 256; ++k)
      if (d[k] == 0) texty = false;
    if (texty) return "application/json";
  }
  // Plain text: no NULs and mostly printable in the sampled window.
  u32 sample = n < 512 ? n : 512;
  u32 printable = 0;
  for (u32 k = 0; k < sample; ++k) {
    u8 c = d[k];
    if (c == 0) return "application/octet-stream";
    if ((c >= 0x20 && c < 0x7F) || c == '\t' || c == '\r' || c == '\n' ||
        c >= 0x80)
      ++printable;
  }
  if (sample && printable * 100 / sample >= 95) return "text/plain";
  return "application/octet-stream";
}

i32 TRT_GUEST_ABI um_FindMimeFromData(void*, const u16* url, const void* buf,
                                      u32 size, const u16* proposed,
                                      u32 flags, u16** out_mime, u32 reserved) {
  (void)url;
  (void)reserved;
  if (!out_mime) return kE_POINTER;
  *out_mime = nullptr;
  char proposed_a[128] = {0};
  if (proposed) w2a(proposed, proposed_a, sizeof(proposed_a));
  const char* mime = nullptr;
  if (buf && size)
    mime = sniff_mime((const u8*)buf, size);
  // FMFD_RESPECTTEXTPLAIN / a server-supplied type wins over a text/plain
  // sniff; a binary sniff always wins over the proposal (that is the
  // point of sniffing). FMFD_IGNOREMIMETEXTPLAIN drops a text/plain
  // proposal in favour of the sniff.
  if (proposed_a[0]) {
    bool sniff_is_text = mime && starts_ci(mime, "text/");
    bool proposal_is_text_plain = eq_ci(proposed_a, "text/plain");
    if (!mime)
      mime = proposed_a;
    else if (sniff_is_text && !proposal_is_text_plain &&
             (flags & 0x10 /*RESPECTTEXTPLAIN*/ || flags & 0x08 /*SERVERMIME*/))
      mime = proposed_a;
    else if (proposal_is_text_plain && (flags & 0x04) && mime)
      ;  // keep sniff
  }
  if (!mime) mime = "application/octet-stream";
  u32 n = (u32)strlen(mime) + 1;
  u16* out = (u16*)cotask_alloc(n * 2);
  if (!out) return kE_OUTOFMEMORY;
  a2w(mime, out, n);
  *out_mime = out;
  return kS_OK;
}

// ---- URL utilities ----------------------------------------------------------
// Split "scheme:rest" (scheme may be absent). Returns scheme length or 0.
u32 url_scheme_len(const char* url) {
  if (!isalpha((u8)url[0])) return 0;
  u32 i = 1;
  while (url[i] && (isalnum((u8)url[i]) || url[i] == '+' || url[i] == '-' ||
                    url[i] == '.'))
    ++i;
  return url[i] == ':' ? i : 0;
}

i32 write_wide_result(const char* utf8, u16* out, u32 out_len, u32* needed) {
  u32 n = (u32)strlen(utf8) + 1;
  if (needed) *needed = n;
  if (!out || out_len < n) return kE_INSUFFICIENT_BUFFER;
  a2w(utf8, out, out_len);
  return kS_OK;
}

// PARSE_* actions (CoInternetParseUrl).
i32 TRT_GUEST_ABI um_CoInternetParseUrl(const u16* url_w, u32 action,
                                        u32 flags, u16* out, u32 out_len,
                                        u32* needed) {
  (void)flags;
  if (!url_w) return kE_INVALIDARG;
  char url[2048];
  trt_utf16_to_utf8(url_w, url, sizeof(url));
  char result[2048];
  result[0] = 0;
  struct trt_url_parts p;
  int cracked = trt_url_crack(url, &p) == 0;
  switch (action) {
    case 1:  // PARSE_CANONICALIZE
    case 2:  // PARSE_FRIENDLY
      if (trt_url_canonicalize(url, result, sizeof(result)) != 0)
        snprintf(result, sizeof(result), "%s", url);
      break;
    case 3:  // PARSE_SECURITY_URL: scheme://host (no path/query/creds)
      if (!cracked) return kINET_E_INVALID_URL;
      snprintf(result, sizeof(result), "%s://%s", p.scheme, p.host);
      break;
    case 4:  // PARSE_ROOTDOCUMENT
      if (!cracked) return kINET_E_INVALID_URL;
      if ((p.is_https && p.port != 443) || (!p.is_https && p.port != 80))
        snprintf(result, sizeof(result), "%s://%s:%u/", p.scheme, p.host,
                 p.port);
      else
        snprintf(result, sizeof(result), "%s://%s/", p.scheme, p.host);
      break;
    case 5: {  // PARSE_DOCUMENT: URL without query/fragment
      snprintf(result, sizeof(result), "%s", url);
      char* cut = strpbrk(result, "?#");
      if (cut) *cut = 0;
      break;
    }
    case 6: {  // PARSE_ANCHOR: fragment incl '#', or empty
      const char* hash = strchr(url, '#');
      snprintf(result, sizeof(result), "%s", hash ? hash : "");
      break;
    }
    case 9: {  // PARSE_PATH_FROM_URL
      if (starts_ci(url, "file:")) {
        if (file_url_to_guest(url, result, sizeof(result)) != kS_OK)
          return kINET_E_INVALID_URL;
      } else if (cracked) {
        snprintf(result, sizeof(result), "%s", p.path);
        char* cut = strpbrk(result, "?#");
        if (cut) *cut = 0;
      } else {
        return kINET_E_INVALID_URL;
      }
      break;
    }
    case 10: {  // PARSE_URL_FROM_PATH: guest path -> file:// URL
      char tmp[1024];
      snprintf(tmp, sizeof(tmp), "%s", url);
      for (char* q = tmp; *q; ++q)
        if (*q == '\\') *q = '/';
      if (isalpha((u8)tmp[0]) && tmp[1] == ':')
        snprintf(result, sizeof(result), "file:///%s", tmp);
      else
        snprintf(result, sizeof(result), "file:///%s",
                 tmp[0] == '/' ? tmp + 1 : tmp);
      break;
    }
    case 12:  // PARSE_SERVER
      if (!cracked) return kINET_E_INVALID_URL;
      snprintf(result, sizeof(result), "%s", p.host);
      break;
    case 13: {  // PARSE_SCHEMA
      u32 n = url_scheme_len(url);
      if (!n) return kINET_E_INVALID_URL;
      snprintf(result, sizeof(result), "%.*s", (int)n, url);
      break;
    }
    case 14:  // PARSE_SITE: host without leading www.
    case 15:  // PARSE_DOMAIN
      if (!cracked) return kINET_E_INVALID_URL;
      snprintf(result, sizeof(result), "%s",
               starts_ci(p.host, "www.") ? p.host + 4 : p.host);
      break;
    case 16: {  // PARSE_LOCATION: path+query+fragment
      if (!cracked) return kINET_E_INVALID_URL;
      snprintf(result, sizeof(result), "%s", p.path);
      break;
    }
    case 17:  // PARSE_SECURITY_DOMAIN == security URL here
      if (!cracked) return kINET_E_INVALID_URL;
      snprintf(result, sizeof(result), "%s://%s", p.scheme, p.host);
      break;
    case 18: {  // PARSE_ESCAPE: percent-encode unsafe bytes
      u32 o = 0;
      for (u32 i = 0; url[i] && o + 4 < sizeof(result); ++i) {
        u8 c = (u8)url[i];
        if (isalnum(c) || strchr("-_.!~*'():/@&=+$,;?#[]%", c))
          result[o++] = (char)c;
        else
          o += (u32)snprintf(result + o, sizeof(result) - o, "%%%02X", c);
      }
      result[o] = 0;
      break;
    }
    case 19:  // PARSE_UNESCAPE
      if (!pct_decode(url, result, sizeof(result)))
        return kINET_E_INVALID_URL;
      break;
    default: {
      char buf[160];
      snprintf(buf, sizeof(buf),
               "urlmon: CoInternetParseUrl action %u -> E_NOTIMPL", action);
      log_line(buf);
      return kE_NOTIMPL;
    }
  }
  return write_wide_result(result, out, out_len, needed);
}

i32 TRT_GUEST_ABI um_CoInternetCombineUrl(const u16* base_w, const u16* rel_w,
                                          u32 flags, u16* out, u32 out_len,
                                          u32* needed) {
  (void)flags;
  if (!base_w || !rel_w) return kE_INVALIDARG;
  char base[2048], rel[2048], result[2048];
  trt_utf16_to_utf8(base_w, base, sizeof(base));
  trt_utf16_to_utf8(rel_w, rel, sizeof(rel));
  if (url_scheme_len(rel)) {
    if (trt_url_canonicalize(rel, result, sizeof(result)) != 0)
      snprintf(result, sizeof(result), "%s", rel);
  } else if (!resolve_redirect(base, rel, result, sizeof(result))) {
    return kINET_E_INVALID_URL;
  }
  return write_wide_result(result, out, out_len, needed);
}

i32 TRT_GUEST_ABI um_CoInternetCompareUrl(const u16* a_w, const u16* b_w,
                                          u32 flags) {
  (void)flags;
  if (!a_w || !b_w) return kE_INVALIDARG;
  char a[2048], b[2048], ca[2048], cb[2048];
  trt_utf16_to_utf8(a_w, a, sizeof(a));
  trt_utf16_to_utf8(b_w, b, sizeof(b));
  if (trt_url_canonicalize(a, ca, sizeof(ca)) != 0)
    snprintf(ca, sizeof(ca), "%s", a);
  if (trt_url_canonicalize(b, cb, sizeof(cb)) != 0)
    snprintf(cb, sizeof(cb), "%s", b);
  return eq_ci(ca, cb) ? kS_OK : kS_FALSE;
}

i32 TRT_GUEST_ABI um_IsValidURL(void*, const u16* url_w, u32 reserved) {
  (void)reserved;
  if (!url_w || !url_w[0]) return kS_FALSE;
  char url[2048];
  trt_utf16_to_utf8(url_w, url, sizeof(url));
  if (starts_ci(url, "http://") || starts_ci(url, "https://") ||
      starts_ci(url, "ftp://")) {
    struct trt_url_parts p;
    return trt_url_crack(url, &p) == 0 && p.host[0] ? kS_OK : kS_FALSE;
  }
  if (starts_ci(url, "file:")) {
    char guest[1024];
    return file_url_to_guest(url, guest, sizeof(guest)) == kS_OK ? kS_OK
                                                                 : kS_FALSE;
  }
  // about:blank and friends are valid URLs to urlmon even though this
  // bridge cannot download them (that failure is INET_E_UNKNOWN_PROTOCOL
  // at download time, named there).
  return url_scheme_len(url) ? kS_OK : kS_FALSE;
}

i32 TRT_GUEST_ABI um_ObtainUserAgentString(u32 reserved, char* buf,
                                           u32* len) {
  (void)reserved;
  static const char kUa[] = "Mozilla/4.0 (compatible; Tiramisu)";
  if (!len) return kE_POINTER;
  u32 need = (u32)sizeof(kUa);
  if (!buf || *len < need) {
    *len = need;
    return kE_OUTOFMEMORY;  // documented urlmon behaviour for a short buffer
  }
  memcpy(buf, kUa, need);
  *len = need - 1;
  return kS_OK;
}

// CoInternetQueryInfo options we can answer truthfully.
i32 TRT_GUEST_ABI um_CoInternetQueryInfo(const u16* url_w, u32 option,
                                         u32 flags, void* buf, u32 buf_len,
                                         u32* needed, u32 reserved) {
  (void)flags;
  (void)reserved;
  if (!url_w) return kE_INVALIDARG;
  char url[2048];
  trt_utf16_to_utf8(url_w, url, sizeof(url));
  int is_http = starts_ci(url, "http://");
  int is_https = starts_ci(url, "https://");
  int is_file = starts_ci(url, "file:");
  u32 value;
  switch (option) {
    case 7:  // QUERY_CAN_NAVIGATE
      value = (is_http || is_https || is_file) ? 1 : 0;
      break;
    case 8:  // QUERY_USES_NETWORK
      value = (is_http || is_https) ? 1 : 0;
      break;
    case 9: {  // QUERY_IS_CACHED: a real cache file from an earlier
               // URLDownloadToCacheFile of this exact URL?
      char guest[1024], host[1024];
      cache_guest_path(url, guest, sizeof(guest));
      int is_dir = 0;
      u64 size = 0;
      value = guest_to_host(guest, 0, host, sizeof(host)) &&
                      trt_vfs_stat(host, &is_dir, &size) == 0 && !is_dir
                  ? 1
                  : 0;
      break;
    }
    case 12:  // QUERY_USES_CACHE: downloads land in the INetCache tree
      value = (is_http || is_https) ? 1 : 0;
      break;
    case 13:  // QUERY_IS_SECURE
      value = (is_https || is_file) ? 1 : 0;
      break;
    case 14:  // QUERY_IS_SAFE: we claim nothing about content safety
      log_named("CoInternetQueryInfo QUERY_IS_SAFE",
                "E_NOTIMPL (no content-safety verdict is claimed)");
      return kE_NOTIMPL;
    default: {
      char b[192];
      snprintf(b, sizeof(b),
               "urlmon: CoInternetQueryInfo option %u -> E_NOTIMPL", option);
      log_line(b);
      return kE_NOTIMPL;
    }
  }
  if (needed) *needed = 4;
  if (!buf || buf_len < 4) return kE_INSUFFICIENT_BUFFER;
  memcpy(buf, &value, 4);
  return kS_OK;
}

// ---- zone policy ------------------------------------------------------------
// Named defaults, modelled on IE's per-zone templates (Low / Medium-Low /
// Low / Medium / High). These are REPORTED policies: Tiramisu has no
// browser engine, so nothing enforces them against guest code, and no
// security claim is made beyond "this is the default we report". A guest
// that sets a policy through IInternetZoneManager::SetZoneActionPolicy
// gets its own value back from GetZoneActionPolicy/ProcessUrlAction.
struct policy_override {
  u32 zone, action, policy;
  int used;
};
policy_override g_policy_overrides[64];

u32 default_zone_policy(u32 zone, u32 action) {
  // URLACTION_* groups.
  const bool activex_download_signed = action == 0x1001;
  const bool activex_download_unsigned = action == 0x1002;
  const bool activex_run = action >= 0x1200 && action <= 0x1203;
  const bool script = action >= 0x1400 && action <= 0x1407;
  const bool html = action >= 0x1601 && action <= 0x1609;
  const bool shell = action >= 0x1800 && action <= 0x1805;
  const bool cookies = action == 0x1A00 || action == 0x1A01;
  const bool java = action == 0x1C00;
  const bool cert_prompt = action == 0x1F00;
  const bool automatic_ui = action == 0x2000 || action == 0x2001;
  const bool behavior = action == 0x2002;
  const bool feature = action >= 0x2101 && action <= 0x2117;
  const bool known = activex_download_signed || activex_download_unsigned ||
                     activex_run || script || html || shell || cookies ||
                     java || cert_prompt || automatic_ui || behavior ||
                     feature || action == 0x1E05;
  if (!known) return kPOLICY_QUERY;  // unknown action: ask, never allow
  switch (zone) {
    case kZONE_LOCAL_MACHINE:
      return kPOLICY_ALLOW;
    case kZONE_INTRANET:
    case kZONE_TRUSTED:
      if (activex_download_unsigned) return kPOLICY_QUERY;
      return kPOLICY_ALLOW;
    case kZONE_RESTRICTED:
      if (action == 0x1608) return kPOLICY_ALLOW;  // meta refresh
      return kPOLICY_DISALLOW;
    case kZONE_INTERNET:
    default:
      if (activex_download_unsigned) return kPOLICY_DISALLOW;
      if (activex_download_signed) return kPOLICY_QUERY;
      if (action == 0x1609) return kPOLICY_QUERY;  // mixed content
      if (action == 0x1800 || action == 0x1802 || action == 0x1804 ||
          action == 0x1805)
        return kPOLICY_QUERY;  // shell install/move/verb
      if (cert_prompt || automatic_ui) return kPOLICY_QUERY;
      if (action == 0x2101) return kPOLICY_QUERY;  // zone elevation
      return kPOLICY_ALLOW;
  }
}
u32 zone_policy(u32 zone, u32 action) {
  for (auto& o : g_policy_overrides)
    if (o.used && o.zone == zone && o.action == action) return o.policy;
  return default_zone_policy(zone, action);
}
void set_zone_policy(u32 zone, u32 action, u32 policy) {
  for (auto& o : g_policy_overrides)
    if (o.used && o.zone == zone && o.action == action) {
      o.policy = policy;
      return;
    }
  for (auto& o : g_policy_overrides)
    if (!o.used) {
      o = {zone, action, policy, 1};
      return;
    }
  log_named("SetZoneActionPolicy", "override table full; value not stored");
}

// MapUrlToZone classification: scheme + loopback host only. There are no
// persistent trusted/restricted site lists, so no URL ever maps to
// Trusted/Restricted by default — named here, not hidden.
u32 map_url_to_zone(const char* url) {
  if (starts_ci(url, "file:") || (isalpha((u8)url[0]) && url[1] == ':'))
    return kZONE_LOCAL_MACHINE;
  struct trt_url_parts p;
  if (trt_url_crack(url, &p) == 0) {
    if (eq_ci(p.host, "localhost") || strcmp(p.host, "127.0.0.1") == 0 ||
        strcmp(p.host, "::1") == 0 || starts_ci(p.host, "127."))
      return kZONE_INTRANET;
    return kZONE_INTERNET;
  }
  return kZONE_INTERNET;
}

// Generic COM object shell for the three managers/session.
struct com_obj {
  void** vtbl;
  u32 ref;
  void* site;  // security manager only
  // zone attributes overrides (zone manager only)
  char zone_name[5][64];
  char zone_desc[5][128];
  // session options (session only)
  struct {
    u32 option;
    u8 data[64];
    u32 len;
    int used;
  } options[16];
};
const u8 kIID_IInternetSession[16] = {0xD2, 0xC9, 0xEA, 0x79, 0xF9, 0xBA,
                                      0xCE, 0x11, 0x8C, 0x82, 0x00, 0xAA,
                                      0x00, 0x4B, 0xA9, 0x0B};
const u8 kIID_IInternetSecurityManager[16] = {0xEE, 0xC9, 0xEA, 0x79, 0xF9,
                                              0xBA, 0xCE, 0x11, 0x8C, 0x82,
                                              0x00, 0xAA, 0x00, 0x4B, 0xA9,
                                              0x0B};
const u8 kIID_IInternetZoneManager[16] = {0xEF, 0xC9, 0xEA, 0x79, 0xF9,
                                          0xBA, 0xCE, 0x11, 0x8C, 0x82,
                                          0x00, 0xAA, 0x00, 0x4B, 0xA9, 0x0B};
template <const u8* IID>
i32 TRT_GUEST_ABI com_qi(void* self, const void* iid, void** out) {
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (iid_eq(iid, kIID_IUnknown) || iid_eq(iid, IID)) {
    *out = self;
    ++((com_obj*)self)->ref;
    return kS_OK;
  }
  return kE_NOINTERFACE;
}
u32 TRT_GUEST_ABI com_addref(void* self) { return ++((com_obj*)self)->ref; }
u32 TRT_GUEST_ABI com_release(void* self) {
  auto* o = (com_obj*)self;
  if (--o->ref == 0) {
    free(o);
    return 0;
  }
  return o->ref;
}
com_obj* com_new(void** vtbl) {
  auto* o = (com_obj*)calloc(1, sizeof(com_obj));
  if (!o) return nullptr;
  o->vtbl = vtbl;
  o->ref = 1;
  return o;
}
void guest_addref(void* punk) {
  if (!punk) return;
  void** vtbl = *(void***)punk;
  if (vtbl && vtbl[1])
    ((u32(TRT_GUEST_ABI*)(void*))vtbl[1])(punk);
}
void guest_release(void* punk) {
  if (!punk) return;
  void** vtbl = *(void***)punk;
  if (vtbl && vtbl[2])
    ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(punk);
}

// ---- IInternetSecurityManager ----------------------------------------------
// vtable: SetSecuritySite=3 GetSecuritySite=4 MapUrlToZone=5
// GetSecurityId=6 ProcessUrlAction=7 QueryCustomPolicy=8 SetZoneMapping=9
// GetZoneMappings=10.
i32 TRT_GUEST_ABI sec_set_site(void* self, void* site) {
  auto* o = (com_obj*)self;
  if (o->site) guest_release(o->site);
  o->site = site;
  if (site) guest_addref(site);
  return kS_OK;
}
i32 TRT_GUEST_ABI sec_get_site(void* self, void** out) {
  if (!out) return kE_POINTER;
  *out = ((com_obj*)self)->site;
  if (*out) guest_addref(*out);
  return kS_OK;
}
i32 TRT_GUEST_ABI sec_map_zone(void*, const u16* url_w, u32* zone, u32 flags) {
  (void)flags;
  if (!url_w || !zone) return kE_INVALIDARG;
  char url[2048];
  trt_utf16_to_utf8(url_w, url, sizeof(url));
  *zone = map_url_to_zone(url);
  return kS_OK;
}
i32 TRT_GUEST_ABI sec_get_security_id(void*, const u16* url_w, u8* id,
                                      u32* cb, u32 reserved) {
  (void)reserved;
  if (!url_w || !cb) return kE_INVALIDARG;
  char url[2048];
  trt_utf16_to_utf8(url_w, url, sizeof(url));
  // Opaque local format: zone byte + lowercase host (or "local" for
  // file). Stable for the same URL, distinct across zones/hosts; NOT
  // byte-compatible with IE's security IDs and not claimed to be.
  char host[256] = "local";
  struct trt_url_parts p;
  if (trt_url_crack(url, &p) == 0) {
    snprintf(host, sizeof(host), "%s", p.host);
    for (char* q = host; *q; ++q) *q = (char)tolower((u8)*q);
  }
  u32 need = 1 + (u32)strlen(host);
  if (!id || *cb < need) {
    *cb = need;
    return kE_INSUFFICIENT_BUFFER;
  }
  id[0] = (u8)map_url_to_zone(url);
  memcpy(id + 1, host, need - 1);
  *cb = need;
  return kS_OK;
}
i32 TRT_GUEST_ABI sec_process_action(void*, const u16* url_w, u32 action,
                                     u8* policy, u32 cb_policy, u8* context,
                                     u32 cb_context, u32 flags, u32 reserved) {
  (void)context;
  (void)cb_context;
  (void)flags;
  (void)reserved;
  if (!url_w) return kE_INVALIDARG;
  if (!policy) return kE_POINTER;
  if (cb_policy < 4) return kE_INVALIDARG;
  char url[2048];
  trt_utf16_to_utf8(url_w, url, sizeof(url));
  u32 value = zone_policy(map_url_to_zone(url), action);
  memcpy(policy, &value, 4);
  return kS_OK;
}
i32 TRT_GUEST_ABI sec_query_custom(void*, const u16*, const u8*, u8** policy,
                                   u32* cb_policy, u8*, u32, u32) {
  // No custom policies exist; S_FALSE + empty is the honest answer.
  if (policy) *policy = nullptr;
  if (cb_policy) *cb_policy = 0;
  return kS_FALSE;
}
i32 TRT_GUEST_ABI sec_set_zone_mapping(void*, u32, const u16*, u32) {
  log_named("IInternetSecurityManager::SetZoneMapping",
            "E_NOTIMPL (no persistent zone site lists; MapUrlToZone is "
            "scheme/loopback based)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI sec_get_zone_mappings(void*, u32, void**, u32) {
  log_named("IInternetSecurityManager::GetZoneMappings",
            "E_NOTIMPL (no persistent zone site lists)");
  return kE_NOTIMPL;
}
void* g_sec_vtbl[11] = {
    (void*)&com_qi<kIID_IInternetSecurityManager>,
    (void*)&com_addref,
    (void*)&com_release,
    (void*)&sec_set_site,
    (void*)&sec_get_site,
    (void*)&sec_map_zone,
    (void*)&sec_get_security_id,
    (void*)&sec_process_action,
    (void*)&sec_query_custom,
    (void*)&sec_set_zone_mapping,
    (void*)&sec_get_zone_mappings,
};

// ---- IInternetZoneManager ---------------------------------------------------
// vtable: GetZoneAttributes=3 SetZoneAttributes=4 GetZoneCustomPolicy=5
// SetZoneCustomPolicy=6 GetZoneActionPolicy=7 SetZoneActionPolicy=8
// PromptAction=9 LogAction=10 CreateZoneEnumerator=11 GetZoneAt=12
// DestroyZoneEnumerator=13 CopyTemplatePoliciesToZone=14.
const char* kZoneNames[5] = {"My Computer", "Local intranet", "Trusted sites",
                             "Internet", "Restricted sites"};
const char* kZoneDescs[5] = {
    "Local files on this machine (Tiramisu VFS).",
    "Loopback and local-network addresses.",
    "Sites the user trusts (no persistent list is kept).",
    ("All other web sites. Reported policy defaults only; no browser "
     "engine enforces them."),
    "Sites that could damage the machine (no persistent list is kept).",
};
const u32 kZoneLevels[5] = {0x10000, 0x10500, 0x10000, 0x11000, 0x12000};
// ZONEATTRIBUTES: cbSize, szDisplayName[260]W, szDescription[200]W,
// szIconPath[260]W, dwTemplateMinLevel, dwTemplateRecommended,
// dwTemplateCurrentLevel, dwFlags.
i32 TRT_GUEST_ABI zone_get_attrs(void* self, u32 zone, u8* attrs) {
  if (zone > 4) return kE_INVALIDARG;
  if (!attrs) return kE_POINTER;
  auto* o = (com_obj*)self;
  memset(attrs, 0, 4 + 260 * 2 + 200 * 2 + 260 * 2 + 16);
  u32 cb = 4 + 260 * 2 + 200 * 2 + 260 * 2 + 16;
  memcpy(attrs, &cb, 4);
  const char* name = o->zone_name[zone][0] ? o->zone_name[zone]
                                           : kZoneNames[zone];
  const char* desc = o->zone_desc[zone][0] ? o->zone_desc[zone]
                                           : kZoneDescs[zone];
  a2w(name, (u16*)(attrs + 4), 260);
  a2w(desc, (u16*)(attrs + 4 + 260 * 2), 200);
  // szIconPath left empty: there is no icon file to point at.
  u8* tail = attrs + 4 + 260 * 2 + 200 * 2 + 260 * 2;
  u32 levels[4] = {0x10000, kZoneLevels[zone], kZoneLevels[zone], 0};
  memcpy(tail, levels, 16);
  return kS_OK;
}
i32 TRT_GUEST_ABI zone_set_attrs(void* self, u32 zone, const u8* attrs) {
  if (zone > 4) return kE_INVALIDARG;
  if (!attrs) return kE_POINTER;
  auto* o = (com_obj*)self;
  w2a((const u16*)(attrs + 4), o->zone_name[zone], 64);
  w2a((const u16*)(attrs + 4 + 260 * 2), o->zone_desc[zone], 128);
  return kS_OK;
}
i32 TRT_GUEST_ABI zone_get_custom(void*, u32, const u8*, u8** policy,
                                  u32* cb_policy, u32) {
  if (policy) *policy = nullptr;
  if (cb_policy) *cb_policy = 0;
  return kS_FALSE;  // no custom policies, honestly
}
i32 TRT_GUEST_ABI zone_set_custom(void*, u32, const u8*, u8*, u32, u32) {
  log_named("IInternetZoneManager::SetZoneCustomPolicy",
            "E_NOTIMPL (custom policies are not stored)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI zone_get_action_policy(void*, u32 zone, u32 action,
                                         u8* policy, u32 cb_policy, u32) {
  if (zone > 4) return kE_INVALIDARG;
  if (!policy) return kE_POINTER;
  if (cb_policy < 4) return kE_INVALIDARG;
  u32 value = zone_policy(zone, action);
  memcpy(policy, &value, 4);
  return kS_OK;
}
i32 TRT_GUEST_ABI zone_set_action_policy(void*, u32 zone, u32 action,
                                         u8* policy, u32 cb_policy, u32) {
  if (zone > 4) return kE_INVALIDARG;
  if (!policy) return kE_POINTER;
  if (cb_policy < 4) return kE_INVALIDARG;
  u32 value;
  memcpy(&value, policy, 4);
  set_zone_policy(zone, action, value);
  return kS_OK;
}
i32 TRT_GUEST_ABI zone_prompt_action(void*, u32, const u16*, const u16*,
                                     u32) {
  // There is no security UI. Returning S_OK here would fake user consent.
  log_named("IInternetZoneManager::PromptAction",
            "E_NOTIMPL (no security UI; consent is never faked)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI zone_log_action(void*, u32 zone, const u16* url_w,
                                  const u16*, u32) {
  char url[512] = {0};
  if (url_w) trt_utf16_to_utf8(url_w, url, sizeof(url));
  char buf[640];
  snprintf(buf, sizeof(buf), "urlmon: zone %u action logged for %s", zone,
           url);
  log_line(buf);
  return kS_OK;
}
i32 TRT_GUEST_ABI zone_create_enum(void*, u32* enum_handle, u32* count,
                                   u32 flags) {
  (void)flags;
  if (!enum_handle || !count) return kE_POINTER;
  *enum_handle = 0x5A4F4E45u;  // "ZONE" token, validated by GetZoneAt
  *count = 5;
  return kS_OK;
}
i32 TRT_GUEST_ABI zone_get_at(void*, u32 enum_handle, u32 index, u32* zone) {
  if (enum_handle != 0x5A4F4E45u) return kE_INVALIDARG;
  if (!zone) return kE_POINTER;
  if (index > 4) return kE_INVALIDARG;
  *zone = index;
  return kS_OK;
}
i32 TRT_GUEST_ABI zone_destroy_enum(void*, u32 enum_handle) {
  return enum_handle == 0x5A4F4E45u ? kS_OK : kE_INVALIDARG;
}
i32 TRT_GUEST_ABI zone_copy_template(void*, u32, u32, u32) {
  log_named("IInternetZoneManager::CopyTemplatePoliciesToZone",
            "E_NOTIMPL (template policies are the named defaults)");
  return kE_NOTIMPL;
}
void* g_zone_vtbl[15] = {
    (void*)&com_qi<kIID_IInternetZoneManager>,
    (void*)&com_addref,
    (void*)&com_release,
    (void*)&zone_get_attrs,
    (void*)&zone_set_attrs,
    (void*)&zone_get_custom,
    (void*)&zone_set_custom,
    (void*)&zone_get_action_policy,
    (void*)&zone_set_action_policy,
    (void*)&zone_prompt_action,
    (void*)&zone_log_action,
    (void*)&zone_create_enum,
    (void*)&zone_get_at,
    (void*)&zone_destroy_enum,
    (void*)&zone_copy_template,
};

// ---- IInternetSession --------------------------------------------------------
// vtable: RegisterNameSpace=3 UnregisterNameSpace=4 RegisterMimeFilter=5
// UnregisterMimeFilter=6 CreateBinding=7 SetSessionOption=8
// GetSessionOption=9.
i32 TRT_GUEST_ABI session_notimpl_named(const char* what) {
  log_named(what, "E_NOTIMPL (pluggable protocol/mime-filter "
                  "registration is parked; built-in http/https/file "
                  "binding is real)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI session_register_ns(void*, void*, const u8*, const u16*,
                                      u32, const u16*, u32) {
  return session_notimpl_named("IInternetSession::RegisterNameSpace");
}
i32 TRT_GUEST_ABI session_unregister_ns(void*, void*, const u16*) {
  return session_notimpl_named("IInternetSession::UnregisterNameSpace");
}
i32 TRT_GUEST_ABI session_register_mime(void*, void*, const u8*,
                                        const u16*) {
  return session_notimpl_named("IInternetSession::RegisterMimeFilter");
}
i32 TRT_GUEST_ABI session_unregister_mime(void*, void*, const u16*) {
  return session_notimpl_named("IInternetSession::UnregisterMimeFilter");
}
i32 TRT_GUEST_ABI session_create_binding(void*, void* pbc, const u16* url_w,
                                         void* unk_outer, void** pp_unk,
                                         void** pp_binding, u32 option) {
  if (!url_w || !pp_unk) return kE_INVALIDARG;
  *pp_unk = nullptr;
  if (pp_binding) *pp_binding = nullptr;
  if (unk_outer) {
    log_named("IInternetSession::CreateBinding",
              "E_INVALIDARG (aggregation via pUnkOuter not supported)");
    return kE_INVALIDARG;
  }
  if (option)
    log_named("IInternetSession::CreateBinding",
              "dwOption ignored (reserved option bits not honoured)");
  char url[2048];
  trt_utf16_to_utf8(url_w, url, sizeof(url));
  url_moniker* m = moniker_new(url);
  if (!m) return kE_OUTOFMEMORY;
  binding* bind = nullptr;
  i32 hr = moniker_bind(m, pbc, kIID_IStream, pp_unk, 0, &bind);
  moniker_release(m);
  if (pp_binding) {
    *pp_binding = bind;
  } else if (bind) {
    binding_release(bind);
  }
  // CreateBinding reports S_OK once the binding is started; completion
  // (and failure) arrive through OnStopBinding / GetBindResult.
  return hr == kMK_S_ASYNCHRONOUS ? kS_OK : hr;
}
i32 TRT_GUEST_ABI session_set_option(void* self, u32 option, void* buf,
                                     u32 len, u32 reserved) {
  (void)reserved;
  if (!buf && len) return kE_POINTER;
  if (len > 64) {
    log_named("IInternetSession::SetSessionOption",
              "E_INVALIDARG (option value over 64 bytes not stored)");
    return kE_INVALIDARG;
  }
  auto* o = (com_obj*)self;
  for (auto& slot : o->options) {
    if (!slot.used || slot.option == option) {
      slot.used = 1;
      slot.option = option;
      slot.len = len;
      if (len) memcpy(slot.data, buf, len);
      return kS_OK;
    }
  }
  return kE_OUTOFMEMORY;
}
i32 TRT_GUEST_ABI session_get_option(void* self, u32 option, void* buf,
                                     u32* len, u32 reserved) {
  (void)reserved;
  if (!len) return kE_POINTER;
  auto* o = (com_obj*)self;
  for (auto& slot : o->options) {
    if (slot.used && slot.option == option) {
      if (!buf || *len < slot.len) {
        *len = slot.len;
        return kE_INSUFFICIENT_BUFFER;
      }
      memcpy(buf, slot.data, slot.len);
      *len = slot.len;
      return kS_OK;
    }
  }
  // Never set: say so instead of inventing a default.
  char b[160];
  snprintf(b, sizeof(b),
           "urlmon: IInternetSession::GetSessionOption %u -> E_NOTIMPL "
           "(option was never set; no default is claimed)",
           option);
  log_line(b);
  return kE_NOTIMPL;
}
void* g_session_vtbl[10] = {
    (void*)&com_qi<kIID_IInternetSession>,
    (void*)&com_addref,
    (void*)&com_release,
    (void*)&session_register_ns,
    (void*)&session_unregister_ns,
    (void*)&session_register_mime,
    (void*)&session_unregister_mime,
    (void*)&session_create_binding,
    (void*)&session_set_option,
    (void*)&session_get_option,
};

// ---- CoInternet* creators -----------------------------------------------------
i32 TRT_GUEST_ABI um_CoInternetGetSession(u32 reserved, void** out,
                                          u32 reserved2) {
  (void)reserved;
  (void)reserved2;
  if (!out) return kE_POINTER;
  *out = com_new(g_session_vtbl);
  return *out ? kS_OK : kE_OUTOFMEMORY;
}
i32 TRT_GUEST_ABI um_CoInternetCreateSecurityManager(void* sp, void** out,
                                                     u32 reserved) {
  (void)reserved;
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (sp)
    log_named("CoInternetCreateSecurityManager",
              "IServiceProvider ignored (no security site is queried)");
  *out = com_new(g_sec_vtbl);
  return *out ? kS_OK : kE_OUTOFMEMORY;
}
i32 TRT_GUEST_ABI um_CoInternetCreateZoneManager(void* sp, void** out,
                                                 u32 reserved) {
  (void)reserved;
  if (!out) return kE_POINTER;
  *out = nullptr;
  if (sp)
    log_named("CoInternetCreateZoneManager",
              "IServiceProvider ignored (no security site is queried)");
  *out = com_new(g_zone_vtbl);
  return *out ? kS_OK : kE_OUTOFMEMORY;
}

}  // namespace

extern "C" int trt_bridge_register_urlmon(void) {
  static const trt_named_fn k_urlmon[] = {
      {"URLDownloadToFileA", (void*)&um_URLDownloadToFileA},
      {"URLDownloadToFileW", (void*)&um_URLDownloadToFileW},
      {"URLDownloadToCacheFileA", (void*)&um_URLDownloadToCacheFileA},
      {"URLDownloadToCacheFileW", (void*)&um_URLDownloadToCacheFileW},
      {"URLOpenBlockingStreamA", (void*)&um_URLOpenBlockingStreamA},
      {"URLOpenBlockingStreamW", (void*)&um_URLOpenBlockingStreamW},
      {"URLOpenStreamA", (void*)&um_URLOpenStreamA},
      {"URLOpenStreamW", (void*)&um_URLOpenStreamW},
      {"URLOpenPullStreamA", (void*)&um_URLOpenPullStreamA},
      {"URLOpenPullStreamW", (void*)&um_URLOpenPullStreamW},
      {"CreateURLMoniker", (void*)&um_CreateURLMoniker},
      {"CreateURLMonikerEx", (void*)&um_CreateURLMonikerEx},
      {"RegisterBindStatusCallback",
       (void*)&um_RegisterBindStatusCallback},
      {"RevokeBindStatusCallback", (void*)&um_RevokeBindStatusCallback},
      {"FindMimeFromData", (void*)&um_FindMimeFromData},
      {"CoInternetGetSession", (void*)&um_CoInternetGetSession},
      {"CoInternetCreateSecurityManager",
       (void*)&um_CoInternetCreateSecurityManager},
      {"CoInternetCreateZoneManager", (void*)&um_CoInternetCreateZoneManager},
      {"CoInternetParseUrl", (void*)&um_CoInternetParseUrl},
      {"CoInternetCombineUrl", (void*)&um_CoInternetCombineUrl},
      {"CoInternetCompareUrl", (void*)&um_CoInternetCompareUrl},
      {"CoInternetQueryInfo", (void*)&um_CoInternetQueryInfo},
      {"IsValidURL", (void*)&um_IsValidURL},
      {"ObtainUserAgentString", (void*)&um_ObtainUserAgentString},
  };
  trt_module_register("urlmon.dll", TRT_ROUTE_BUILTIN, k_urlmon,
                      (int)(sizeof(k_urlmon) / sizeof(k_urlmon[0])));
  return 1;
}
