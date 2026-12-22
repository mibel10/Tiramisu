// tiramisu/src/trt/bridge_d3d10.cpp
// D3D10 / D3D10.1 -> host D3D11 translation (R3 slice 1).
//
// Why a wrapper and not the raw host device (the D3D11 bridge hands the
// guest the host device directly): ID3D10Device's vtable is a different
// interface from ID3D11Device's (immediate-context methods live ON the
// D3D10 device), so the guest must get an object whose slots are the
// D3D10 ones. Each slot forwards to the matching host ID3D11Device /
// ID3D11DeviceContext slot. Child objects (buffers, textures, views,
// states, shaders, queries) get the same treatment: a wrapper with the
// ID3D10* vtable holding a strong ref to the host ID3D11* object, an
// identity cache (host ptr -> wrapper) so Get* calls hand back the
// identical wrapper pointer the guest created, and a stored copy of the
// guest desc so GetDesc round-trips exactly even where the host desc
// layout differs (blend state, DSV, RTV dimension remap).
//
// Honesty rules (same as the rest of the tree): unmapped surface
// returns a documented failure AND logs by name; never fake success.
// Parked in this slice, all named-fail: ID3D10StateBlock capture/apply
// and the state-block mask helpers (mask layout unverifiable from any
// local header, and a wrong-size bytewise op would corrupt guest
// memory), shader reflection, the binary effect runtime
// (CreateEffectFromMemory family, same class as the .fxo gap),
// counters, and the D3D10CompileShader family when no host compiler
// hook is installed.
//
// PE32 note: guest structs are read in PE64 layout, same convention as
// the D3D11 bridge; PE32 COM struct translation is the x86 layer's
// problem today.

#include "bridge_d3d10.h"
#include "bridge_d3d.h"
#include "thunk.h"

#include <atomic>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>

namespace {

// ---- HRESULTs (documented values, spelled out; no Windows headers) ----
constexpr int kS_OK = 0;
constexpr int kE_NOTIMPL = static_cast<int>(0x80004001u);
constexpr int kE_NOINTERFACE = static_cast<int>(0x80004002u);
constexpr int kE_INVALIDARG = static_cast<int>(0x80070057u);
constexpr int kDXGI_UNSUPPORTED = static_cast<int>(0x887A0004u);

constexpr u32 kMagicObj = 0xD3100B10u;   // child wrapper
constexpr u32 kMagicDev = 0xD310DE71u;   // device wrapper
constexpr u32 kMagicBlob = 0xD310B10Bu;  // ID3D10Blob

// Rate-limited named log: first few, then silent (a guest in a retry
// loop must not flood the log; the first lines already name the gap).
void named_log(const char* what, const char* result) {
  static std::atomic<int> budget{64};
  if (budget.fetch_sub(1, std::memory_order_relaxed) <= 0) return;
  char line[192];
  snprintf(line, sizeof(line), "d3d10: %s -> %s", what, result);
  trt_core_log(line);
}

bool guid_eq(const void* g, u32 d1, u16 d2, u16 d3, u8 b0, u8 b1, u8 b2,
             u8 b3, u8 b4, u8 b5, u8 b6, u8 b7) {
  if (!g) return false;
  const u8* p = static_cast<const u8*>(g);
  u32 v1; u16 v2, v3;
  memcpy(&v1, p, 4); memcpy(&v2, p + 4, 2); memcpy(&v3, p + 6, 2);
  return v1 == d1 && v2 == d2 && v3 == d3 && p[8] == b0 && p[9] == b1 &&
         p[10] == b2 && p[11] == b3 && p[12] == b4 && p[13] == b5 &&
         p[14] == b6 && p[15] == b7;
}

// The 9b7e4cXX family: {9b7e4cXX-342c-4106-a19f-4f2704f689f0}.
bool guid_9b(const void* g, u8 xx) {
  return guid_eq(g, 0x9b7e4c00u | xx, 0x342c, 0x4106, 0xa1, 0x9f, 0x4f,
                 0x27, 0x04, 0xf6, 0x89, 0xf0);
}
bool is_iunknown(const void* g) {
  return guid_eq(g, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
}

struct Guid { u32 d1; u16 d2, d3; u8 b[8]; };
void guid_write(void* out, const Guid& g) {
  u8* p = static_cast<u8*>(out);
  memcpy(p, &g.d1, 4); memcpy(p + 4, &g.d2, 2); memcpy(p + 6, &g.d3, 2);
  memcpy(p + 8, g.b, 8);
}
// Verified host IIDs (only these two are translated; see OpenSharedResource).
const Guid kIidD3D11Texture2D{0x6f15aaf2u, 0xd208, 0x4e89,
                              {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
const Guid kIidD3D11Resource{0xdc8e63f3u, 0xd12b, 0x4952,
                             {0xb4, 0x7b, 0x5e, 0x45, 0x02, 0x6a, 0x86, 0x2d}};

// ---- host COM slot access ----
// All host calls go through the vtable with TRT_GUEST_ABI fn pointers:
// the real console objects and the offline fakes share that shape.
// Null slot -> caller named-fails; never crash on a partial fake.
void* host_slot(void* obj, int slot) {
  if (!obj) return nullptr;
  void** vt = *static_cast<void***>(obj);
  return vt ? vt[slot] : nullptr;
}
using fn_qi = int (TRT_GUEST_ABI*)(void*, const void*, void**);
using fn_addref = u32 (TRT_GUEST_ABI*)(void*);
using fn_release = u32 (TRT_GUEST_ABI*)(void*);

void host_addref(void* obj) {
  if (void* s = host_slot(obj, 1)) ((fn_addref)s)(obj);
}
void host_release(void* obj) {
  if (obj) {
    if (void* s = host_slot(obj, 2)) ((fn_release)s)(obj);
  }
}

enum class Kind : u32 {
  Buffer, Tex1D, Tex2D, Tex3D, SRV, SRV1, RTV, DSV,
  VS, GS, PS, Layout, Sampler, Blend, Blend1, DepthStencil, Raster,
  Query, Predicate, Counter,
};

struct Device;
struct Obj {
  const void* const* vtbl;
  u32 magic;
  Kind kind;
  std::atomic<u32> ref;
  void* host;      // strong ref, adopted at wrap time
  Device* dev;     // strong ref
  u32 aux;         // query type for Query/Predicate
  u32 desc_len;
  u8 desc[320];    // stored guest desc (largest: D3D10_BLEND_DESC1 = 264)
};

struct DxgiSub {
  const void* const* vtbl;
  Device* dev;
};

struct Device {
  const void* const* vtbl;
  u32 magic;
  std::atomic<u32> ref;
  void* host_dev;  // strong ref
  void* host_ctx;  // strong ref
  u32 flags;       // guest creation flags, verbatim
  u32 level;       // negotiated D3D10_FEATURE_LEVEL1 value
  u32 text_w, text_h;
  u32 so_offsets[4];
  DxgiSub dxgi;    // stable IDXGIDevice sub-object (identity)
};

std::mutex g_cache_mu;
std::unordered_map<void*, Obj*> g_cache;  // host ptr -> wrapper (weak)

const void* const* vtbl_for(Kind k);  // defined with the vtables below

bool is_our_obj(const void* p) {
  if (!p) return false;
  const Obj* o = static_cast<const Obj*>(p);
  // Vtbl first: a raw host object's vtbl is never one of ours, and
  // reading wrapper fields before this check would trust guest data.
  static const Kind kinds[] = {
      Kind::Buffer, Kind::Tex1D, Kind::Tex2D, Kind::Tex3D, Kind::SRV,
      Kind::SRV1, Kind::RTV, Kind::DSV, Kind::VS, Kind::GS, Kind::PS,
      Kind::Layout, Kind::Sampler, Kind::Blend, Kind::Blend1,
      Kind::DepthStencil, Kind::Raster, Kind::Query, Kind::Predicate,
      Kind::Counter};
  for (Kind k : kinds)
    if (o->vtbl == vtbl_for(k)) return o->magic == kMagicObj;
  return false;
}

// Guest child pointer -> host pointer. nullptr stays nullptr; our
// wrapper unwraps; anything else passes through as a raw host object
// (the swapchain backbuffer case: GetBuffer hands the guest the raw
// host texture, layout-compatible as ID3D10Texture2D).
void* unwrap(void* p) {
  if (!p) return nullptr;
  if (is_our_obj(p)) return static_cast<Obj*>(p)->host;
  return p;
}

u32 dev_addref(Device* d) { return d->ref.fetch_add(1) + 1; }
u32 dev_release(Device* d);  // below, after Obj release

// Best-effort guest desc for a host object wrapped on the fly (no guest
// desc was stored): resources and the layout-identical states can be
// read back from the host. Views/blend cannot (layout differs and the
// guest desc is not recoverable in general) -> left zeroed, documented
// in the slice notes; GetDesc then returns zeros rather than inventing.
void fill_desc_from_host(Obj* o) {
  int slot = -1;
  u32 want = 0;
  switch (o->kind) {
    case Kind::Buffer: slot = 12; want = 24; break;   // +stride trailing
    case Kind::Tex1D: slot = 12; want = 32; break;
    case Kind::Tex2D: slot = 12; want = 40; break;
    case Kind::Tex3D: slot = 12; want = 36; break;
    case Kind::Sampler: slot = 7; want = 52; break;
    case Kind::DepthStencil: slot = 7; want = 52; break;
    case Kind::Raster: slot = 7; want = 40; break;   // +ForcedSampleCount
    case Kind::SRV: case Kind::SRV1: slot = 8; want = 24; break;
    default: return;
  }
  void* s = host_slot(o->host, slot);
  if (!s) return;
  memset(o->desc, 0, sizeof(o->desc));
  using fn = void (TRT_GUEST_ABI*)(void*, void*);
  ((fn)s)(o->host, o->desc);
  o->desc_len = want;
}

// Wrap a host object, ADOPTING the caller's strong ref. Identity: if
// this host ptr already has a wrapper, return it (AddRef'd) and drop
// the duplicate host ref.
Obj* wrap_adopt(Device* dev, Kind kind, void* host, const void* desc,
                u32 desc_len, u32 aux = 0) {
  if (!host) return nullptr;
  {
    std::lock_guard<std::mutex> lock(g_cache_mu);
    auto it = g_cache.find(host);
    if (it != g_cache.end()) {
      Obj* o = it->second;
      o->ref.fetch_add(1);
      host_release(host);
      return o;
    }
  }
  Obj* o = new Obj{};
  o->vtbl = vtbl_for(kind);
  o->magic = kMagicObj;
  o->kind = kind;
  o->ref.store(1);
  o->host = host;
  o->dev = dev;
  dev_addref(dev);
  o->aux = aux;
  if (desc && desc_len) {
    if (desc_len > sizeof(o->desc)) desc_len = sizeof(o->desc);
    memcpy(o->desc, desc, desc_len);
    o->desc_len = desc_len;
  } else {
    fill_desc_from_host(o);
  }
  {
    std::lock_guard<std::mutex> lock(g_cache_mu);
    // Lost a race: keep the first wrapper (identity), drop ours.
    auto it = g_cache.find(host);
    if (it != g_cache.end()) {
      Obj* first = it->second;
      first->ref.fetch_add(1);
      host_release(host);
      dev_release(dev);
      delete o;
      return first;
    }
    g_cache[host] = o;
  }
  return o;
}

u32 obj_addref(Obj* o) { return o->ref.fetch_add(1) + 1; }
u32 obj_release(Obj* o) {
  u32 r = o->ref.fetch_sub(1) - 1;
  if (r == 0) {
    {
      std::lock_guard<std::mutex> lock(g_cache_mu);
      auto it = g_cache.find(o->host);
      if (it != g_cache.end() && it->second == o) g_cache.erase(it);
    }
    host_release(o->host);
    Device* d = o->dev;
    delete o;
    dev_release(d);
  }
  return r;
}

u32 dev_release(Device* d) {
  u32 r = d->ref.fetch_sub(1) - 1;
  if (r == 0) {
    host_release(d->host_ctx);
    host_release(d->host_dev);
    delete d;
  }
  return r;
}

// ---- child wrapper methods (ID3D10DeviceChild + per-kind own slots) ----
// DeviceChild layout matches ID3D11DeviceChild: QI0 AddRef1 Release2
// GetDevice3 GetPrivateData4 SetPrivateData5 SetPrivateDataInterface6.


bool qi_accepts(Kind k, const void* riid) {
  if (is_iunknown(riid)) return true;
  if (guid_9b(riid, 0x00)) return true;  // ID3D10DeviceChild
  switch (k) {
    case Kind::Buffer: return guid_9b(riid, 0x01) || guid_9b(riid, 0x02);
    case Kind::Tex1D: return guid_9b(riid, 0x01) || guid_9b(riid, 0x03);
    case Kind::Tex2D: return guid_9b(riid, 0x01) || guid_9b(riid, 0x04);
    case Kind::Tex3D: return guid_9b(riid, 0x01) || guid_9b(riid, 0x05);
    case Kind::SRV:
      return guid_eq(riid, 0xc902b03fu, 0x60a7, 0x49ba, 0x99, 0x36, 0x2a,
                     0x3a, 0xb3, 0x7a, 0x7e, 0x33) || guid_9b(riid, 0x07);
    case Kind::SRV1:
      return guid_eq(riid, 0xc902b03fu, 0x60a7, 0x49ba, 0x99, 0x36, 0x2a,
                     0x3a, 0xb3, 0x7a, 0x7e, 0x33) || guid_9b(riid, 0x07) ||
             guid_9b(riid, 0x87);
    case Kind::RTV:
      return guid_eq(riid, 0xc902b03fu, 0x60a7, 0x49ba, 0x99, 0x36, 0x2a,
                     0x3a, 0xb3, 0x7a, 0x7e, 0x33) || guid_9b(riid, 0x08);
    case Kind::DSV:
      return guid_eq(riid, 0xc902b03fu, 0x60a7, 0x49ba, 0x99, 0x36, 0x2a,
                     0x3a, 0xb3, 0x7a, 0x7e, 0x33) || guid_9b(riid, 0x09);
    case Kind::VS: return guid_9b(riid, 0x0a);
    case Kind::Layout: return guid_9b(riid, 0x0b);
    case Kind::Sampler: return guid_9b(riid, 0x0c);
    case Kind::Query:
      return guid_9b(riid, 0x0d) || guid_9b(riid, 0x0e);
    case Kind::Predicate:
      return guid_9b(riid, 0x0d) || guid_9b(riid, 0x0e) ||
             guid_9b(riid, 0x10);
    case Kind::Counter:
      return guid_9b(riid, 0x0d) || guid_9b(riid, 0x11);
    case Kind::GS:
      return guid_eq(riid, 0x6316be88u, 0x54cd, 0x4040, 0xab, 0x44, 0x20,
                     0x46, 0x1b, 0xc8, 0x1f, 0x68);
    case Kind::PS:
      return guid_eq(riid, 0x4968b601u, 0x9d00, 0x4cde, 0x83, 0x46, 0x8e,
                     0x7f, 0x67, 0x58, 0x19, 0xb6);
    case Kind::Blend:
      return guid_eq(riid, 0xedad8d19u, 0x8a35, 0x4d6d, 0x85, 0x66, 0x2e,
                     0xa2, 0x76, 0xc3, 0xec, 0x61);
    case Kind::Blend1:
      return guid_eq(riid, 0xedad8d19u, 0x8a35, 0x4d6d, 0x85, 0x66, 0x2e,
                     0xa2, 0x76, 0xc3, 0xec, 0x61) ||
             guid_eq(riid, 0xedad8d99u, 0x8a35, 0x4d6d, 0x85, 0x66, 0x2e,
                     0xa2, 0x76, 0xc3, 0xec, 0x61);
    case Kind::DepthStencil:
      return guid_eq(riid, 0x2b4b1cc8u, 0xa4ad, 0x41f8, 0x83, 0x22, 0xca,
                     0x86, 0xfc, 0x3e, 0xc6, 0x75);
    case Kind::Raster:
      return guid_eq(riid, 0xa2a07292u, 0x89af, 0x4345, 0xbe, 0x2e, 0xc5,
                     0x3d, 0x9f, 0xbb, 0x6e, 0x9f);
  }
  return false;
}

int TRT_GUEST_ABI obj_qi(void* self, const void* riid, void** out) {
  if (!out) return kE_INVALIDARG;
  *out = nullptr;
  Obj* o = static_cast<Obj*>(self);
  if (!riid) return kE_INVALIDARG;
  if (qi_accepts(o->kind, riid)) {
    obj_addref(o);
    *out = o;  // identity: every accepted IID is the same wrapper
    return kS_OK;
  }
  named_log("ID3D10DeviceChild::QueryInterface(unknown IID)",
            "E_NOINTERFACE");
  return kE_NOINTERFACE;
}
u32 TRT_GUEST_ABI obj_addref_g(void* self) {
  return obj_addref(static_cast<Obj*>(self));
}
u32 TRT_GUEST_ABI obj_release_g(void* self) {
  return obj_release(static_cast<Obj*>(self));
}
void TRT_GUEST_ABI obj_get_device(void* self, void** out) {
  if (!out) return;
  Obj* o = static_cast<Obj*>(self);
  dev_addref(o->dev);
  *out = o->dev;
}
int TRT_GUEST_ABI obj_get_private(void* self, const void* guid, u32* size,
                                  void* data) {
  Obj* o = static_cast<Obj*>(self);
  void* s = host_slot(o->host, 4);
  if (!s) { named_log("GetPrivateData (no host slot)", "E_NOTIMPL"); return kE_NOTIMPL; }
  using fn = int (TRT_GUEST_ABI*)(void*, const void*, u32*, void*);
  return ((fn)s)(o->host, guid, size, data);
}
int TRT_GUEST_ABI obj_set_private(void* self, const void* guid, u32 size,
                                  const void* data) {
  Obj* o = static_cast<Obj*>(self);
  void* s = host_slot(o->host, 5);
  if (!s) { named_log("SetPrivateData (no host slot)", "E_NOTIMPL"); return kE_NOTIMPL; }
  using fn = int (TRT_GUEST_ABI*)(void*, const void*, u32, const void*);
  return ((fn)s)(o->host, guid, size, data);
}
int TRT_GUEST_ABI obj_set_private_iface(void* self, const void* guid,
                                        void* iface) {
  Obj* o = static_cast<Obj*>(self);
  void* s = host_slot(o->host, 6);
  if (!s) { named_log("SetPrivateDataInterface (no host slot)", "E_NOTIMPL"); return kE_NOTIMPL; }
  // Host stores the guest pointer verbatim; it comes back through
  // GetPrivateData unchanged. Acceptable: the host only AddRefs it.
  using fn = int (TRT_GUEST_ABI*)(void*, const void*, void*);
  return ((fn)s)(o->host, guid, iface);
}

// Resource own slots: GetType7 SetEvictionPriority8 GetEvictionPriority9
// (D3D10_RESOURCE_DIMENSION values equal D3D11's).
u32 TRT_GUEST_ABI res_get_type(void* self) {
  Obj* o = static_cast<Obj*>(self);
  void* s = host_slot(o->host, 7);
  if (s) {
    using fn = u32 (TRT_GUEST_ABI*)(void*);
    return ((fn)s)(o->host);
  }
  switch (o->kind) {
    case Kind::Buffer: return 1;
    case Kind::Tex1D: return 2;
    case Kind::Tex2D: return 3;
    case Kind::Tex3D: return 4;
    default: return 0;
  }
}
void TRT_GUEST_ABI res_set_evict(void* self, u32 prio) {
  Obj* o = static_cast<Obj*>(self);
  if (void* s = host_slot(o->host, 8)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32);
    ((fn)s)(o->host, prio);
  }
}
u32 TRT_GUEST_ABI res_get_evict(void* self) {
  Obj* o = static_cast<Obj*>(self);
  if (void* s = host_slot(o->host, 9)) {
    using fn = u32 (TRT_GUEST_ABI*)(void*);
    return ((fn)s)(o->host);
  }
  return 0;
}

// Map/Unmap forward to the host immediate context (Map14/Unmap15).
// D3D10_MAP values equal D3D11_MAP.
int ctx_map(Obj* o, u32 sub, u32 map_type, u32 flags, u32* mapped3) {
  void* ctx = o->dev->host_ctx;
  void* s = host_slot(ctx, 14);
  if (!s) { named_log("Map (no host context Map)", "E_NOTIMPL"); return kE_NOTIMPL; }
  using fn = int (TRT_GUEST_ABI*)(void*, void*, u32, u32, u32, void*);
  return ((fn)s)(ctx, o->host, sub, map_type, flags, mapped3);
}
int TRT_GUEST_ABI buf_map(void* self, u32 map_type, u32 flags, void** data) {
  if (!data) return kE_INVALIDARG;
  *data = nullptr;
  u32 mapped[4] = {};  // {void* pData; u32 RowPitch; u32 DepthPitch} + pad
  int hr = ctx_map(static_cast<Obj*>(self), 0, map_type, flags, mapped);
  if (hr >= 0) memcpy(data, mapped, sizeof(void*));
  return hr;
}
int TRT_GUEST_ABI tex_map(void* self, u32 sub, u32 map_type, u32 flags,
                          void* mapped_out) {
  if (!mapped_out) return kE_INVALIDARG;
  Obj* o = static_cast<Obj*>(self);
  u32 mapped[4] = {};
  int hr = ctx_map(o, sub, map_type, flags, mapped);
  if (hr >= 0) {
    // D3D10_MAPPED_TEXTURE2D{pData,RowPitch} / 3D{+DepthPitch}: same
    // prefix as D3D11_MAPPED_SUBRESOURCE.
    memcpy(mapped_out, mapped, o->kind == Kind::Tex3D ? 16 : 12);
  }
  return hr;
}
void ctx_unmap(Obj* o, u32 sub) {
  void* ctx = o->dev->host_ctx;
  if (void* s = host_slot(ctx, 15)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, u32);
    ((fn)s)(ctx, o->host, sub);
  }
}
void TRT_GUEST_ABI buf_unmap(void* self) { ctx_unmap(static_cast<Obj*>(self), 0); }
void TRT_GUEST_ABI tex_unmap(void* self, u32 sub) {
  ctx_unmap(static_cast<Obj*>(self), sub);
}

void copy_desc(Obj* o, void* out, u32 guest_size) {
  if (!out) return;
  memset(out, 0, guest_size);
  u32 n = o->desc_len < guest_size ? o->desc_len : guest_size;
  memcpy(out, o->desc, n);
}
// GetDesc slot position differs per family; size per kind.
u32 guest_desc_size(Kind k) {
  switch (k) {
    case Kind::Buffer: return 24;
    case Kind::Tex1D: return 32;
    case Kind::Tex2D: return 40;
    case Kind::Tex3D: return 36;
    case Kind::SRV: case Kind::SRV1: return 24;
    case Kind::RTV: return 24;
    case Kind::DSV: return 24;
    case Kind::Blend: return 68;
    case Kind::Blend1: return 264;
    case Kind::DepthStencil: return 52;
    case Kind::Raster: return 40;
    case Kind::Sampler: return 52;
    case Kind::Query: case Kind::Predicate: return 8;
    case Kind::Counter: return 12;
    default: return 0;
  }
}
void TRT_GUEST_ABI obj_get_desc(void* self, void* out) {
  Obj* o = static_cast<Obj*>(self);
  if (o->kind == Kind::Blend1) {
    // Slot 7 is GetDesc(D3D10_BLEND_DESC*): synthesize from stored DESC1
    // (factors from RT0, per-RT enable/mask verbatim).
    if (!out) return;
    u8* d = static_cast<u8*>(out);
    memset(d, 0, 68);
    const u32* s = reinterpret_cast<const u32*>(o->desc);
    memcpy(d, s, 4);  // AlphaToCoverageEnable
    for (int i = 0; i < 8; ++i) {
      const u32* rt = s + 2 + i * 8;  // DESC1 RT stride 32 bytes
      memcpy(d + 4 + i * 4, rt, 4);           // BlendEnable[i]
      d[60 + i] = static_cast<u8>(rt[7]);     // RenderTargetWriteMask[i]
    }
    memcpy(d + 36, s + 2 + 1, 24);  // Src..BlendOpAlpha from RT0
    return;
  }
  copy_desc(o, out, guest_desc_size(o->kind));
}
void TRT_GUEST_ABI obj_get_desc1(void* self, void* out) {
  Obj* o = static_cast<Obj*>(self);
  copy_desc(o, out, guest_desc_size(o->kind));  // SRV1 desc / Blend DESC1
}

// View::GetResource(7): wrap the host resource, kind from host GetType.
void TRT_GUEST_ABI view_get_resource(void* self, void** out) {
  if (!out) return;
  *out = nullptr;
  Obj* o = static_cast<Obj*>(self);
  void* s = host_slot(o->host, 7);
  if (!s) { named_log("View::GetResource (no host slot)", "null"); return; }
  void* res = nullptr;
  using fn = void (TRT_GUEST_ABI*)(void*, void**);
  ((fn)s)(o->host, &res);
  if (!res) return;
  Kind k = Kind::Tex2D;
  if (void* gt = host_slot(res, 7)) {
    using gfn = u32 (TRT_GUEST_ABI*)(void*);
    switch (((gfn)gt)(res)) {
      case 1: k = Kind::Buffer; break;
      case 2: k = Kind::Tex1D; break;
      case 4: k = Kind::Tex3D; break;
      default: k = Kind::Tex2D; break;
    }
  }
  *out = wrap_adopt(o->dev, k, res, nullptr, 0);
}

// Asynchronous: Begin7 End8 GetData9 GetDataSize10 -> context 27/28/29.
void TRT_GUEST_ABI async_begin(void* self) {
  Obj* o = static_cast<Obj*>(self);
  void* ctx = o->dev->host_ctx;
  if (void* s = host_slot(ctx, 27)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*);
    ((fn)s)(ctx, o->host);
  }
}
void TRT_GUEST_ABI async_end(void* self) {
  Obj* o = static_cast<Obj*>(self);
  void* ctx = o->dev->host_ctx;
  if (void* s = host_slot(ctx, 28)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*);
    ((fn)s)(ctx, o->host);
  }
}
int TRT_GUEST_ABI async_get_data(void* self, void* data, u32 size, u32 flags) {
  Obj* o = static_cast<Obj*>(self);
  void* ctx = o->dev->host_ctx;
  void* s = host_slot(ctx, 29);
  if (!s) { named_log("Asynchronous::GetData (no host slot)", "E_NOTIMPL"); return kE_NOTIMPL; }
  using fn = int (TRT_GUEST_ABI*)(void*, void*, void*, u32, u32);
  return ((fn)s)(ctx, o->host, data, size, flags);
}
u32 TRT_GUEST_ABI async_get_data_size(void* self) {
  Obj* o = static_cast<Obj*>(self);
  // D3D10_QUERY data sizes; enum values equal D3D11's.
  switch (o->aux) {
    case 0: return 4;    // EVENT (BOOL)
    case 1: return 8;    // OCCLUSION (UINT64)
    case 2: return 8;    // TIMESTAMP (UINT64)
    case 3: return 16;   // TIMESTAMP_DISJOINT {u64, u32, BOOL}
    case 4: return 88;   // PIPELINE_STATISTICS (11 x UINT64)
    case 5: return 4;    // OCCLUSION_PREDICATE (BOOL)
    case 6: return 16;   // SO_STATISTICS (2 x UINT64)
    case 7: return 4;    // SO_OVERFLOW_PREDICATE (BOOL)
    default: return 0;
  }
}

// Vtables. Slot counts are SDK-exact per interface.
#define CHILD_HEAD \
  (const void*)&obj_qi, (const void*)&obj_addref_g, \
  (const void*)&obj_release_g, (const void*)&obj_get_device, \
  (const void*)&obj_get_private, (const void*)&obj_set_private, \
  (const void*)&obj_set_private_iface
const void* const kVtblBuffer[] = {CHILD_HEAD, (const void*)&res_get_type,
    (const void*)&res_set_evict, (const void*)&res_get_evict,
    (const void*)&buf_map, (const void*)&buf_unmap,
    (const void*)&obj_get_desc};
const void* const kVtblTex[] = {CHILD_HEAD, (const void*)&res_get_type,
    (const void*)&res_set_evict, (const void*)&res_get_evict,
    (const void*)&tex_map, (const void*)&tex_unmap,
    (const void*)&obj_get_desc};
const void* const kVtblView[] = {CHILD_HEAD,
    (const void*)&view_get_resource, (const void*)&obj_get_desc};
const void* const kVtblView1[] = {CHILD_HEAD,
    (const void*)&view_get_resource, (const void*)&obj_get_desc,
    (const void*)&obj_get_desc1};
const void* const kVtblState[] = {CHILD_HEAD, (const void*)&obj_get_desc};
const void* const kVtblBlend1[] = {CHILD_HEAD, (const void*)&obj_get_desc,
    (const void*)&obj_get_desc1};
const void* const kVtblShader[] = {CHILD_HEAD};
const void* const kVtblQuery[] = {CHILD_HEAD, (const void*)&async_begin,
    (const void*)&async_end, (const void*)&async_get_data,
    (const void*)&async_get_data_size, (const void*)&obj_get_desc};
#undef CHILD_HEAD

const void* const* vtbl_for(Kind k) {
  switch (k) {
    case Kind::Buffer: return kVtblBuffer;
    case Kind::Tex1D: case Kind::Tex2D: case Kind::Tex3D: return kVtblTex;
    case Kind::SRV: case Kind::RTV: case Kind::DSV: return kVtblView;
    case Kind::SRV1: return kVtblView1;
    case Kind::Blend1: return kVtblBlend1;
    case Kind::Blend: case Kind::DepthStencil: case Kind::Raster:
    case Kind::Sampler: return kVtblState;
    case Kind::Query: case Kind::Predicate: case Kind::Counter:
      return kVtblQuery;
    default: return kVtblShader;  // VS/GS/PS/Layout: DeviceChild only
  }
}

// ---- ID3D10Device[1] wrapper: 98 slots + 3 (Device1) ----
// Host slot numbers are ID3D11Device (D) / ID3D11DeviceContext (C).

Device* as_dev(void* self) { return static_cast<Device*>(self); }

int TRT_GUEST_ABI dev_qi(void* self, const void* riid, void** out);
u32 TRT_GUEST_ABI dev_addref_g(void* self) { return dev_addref(as_dev(self)); }
u32 TRT_GUEST_ABI dev_release_g(void* self) { return dev_release(as_dev(self)); }

// Array set/get helpers. num is clamped to the D3D10 documented max;
// a null guest array with num>0 is treated as all-null bindings.
void set_array(Device* d, int ctx_slot, u32 start, u32 num, void* const* in,
               u32 max_n, const char* what) {
  if (num > max_n) num = max_n;
  void* tmp[128];
  for (u32 i = 0; i < num; ++i) tmp[i] = in ? unwrap(in[i]) : nullptr;
  void* ctx = d->host_ctx;
  void* s = host_slot(ctx, ctx_slot);
  if (!s) { named_log(what, "no host context slot (dropped)"); return; }
  using fn = void (TRT_GUEST_ABI*)(void*, u32, u32, void* const*);
  ((fn)s)(ctx, start, num, num ? tmp : nullptr);
}
void get_array(Device* d, int ctx_slot, u32 start, u32 num, void** out,
               Kind kind, u32 max_n, const char* what) {
  if (!out) return;
  if (num > max_n) num = max_n;
  void* tmp[128] = {};
  void* ctx = d->host_ctx;
  void* s = host_slot(ctx, ctx_slot);
  if (!s) {
    named_log(what, "no host context slot (nulls)");
    for (u32 i = 0; i < num; ++i) out[i] = nullptr;
    return;
  }
  using fn = void (TRT_GUEST_ABI*)(void*, u32, u32, void**);
  ((fn)s)(ctx, start, num, tmp);
  for (u32 i = 0; i < num; ++i)
    out[i] = tmp[i] ? wrap_adopt(d, kind, tmp[i], nullptr, 0) : nullptr;
}
void set_shader(Device* d, int ctx_slot, void* shader, const char* what) {
  void* ctx = d->host_ctx;
  void* s = host_slot(ctx, ctx_slot);
  if (!s) { named_log(what, "no host context slot (dropped)"); return; }
  using fn = void (TRT_GUEST_ABI*)(void*, void*, void*, u32);
  ((fn)s)(ctx, unwrap(shader), nullptr, 0);  // no class instances in D3D10
}
void get_shader(Device* d, int ctx_slot, void** out, Kind kind,
                const char* what) {
  if (!out) return;
  *out = nullptr;
  void* ctx = d->host_ctx;
  void* s = host_slot(ctx, ctx_slot);
  if (!s) { named_log(what, "no host context slot (null)"); return; }
  void* host = nullptr;
  void* inst = nullptr;
  u32 n_inst = 0;
  using fn = void (TRT_GUEST_ABI*)(void*, void**, void**, u32*);
  ((fn)s)(ctx, &host, &inst, &n_inst);
  if (host) *out = wrap_adopt(d, kind, host, nullptr, 0);
}

#define DEV_SET_ARRAY(name, slot, maxn)                                     \
  void TRT_GUEST_ABI name(void* self, u32 start, u32 num, void* const* in) {\
    set_array(as_dev(self), slot, start, num, in, maxn, #name);             \
  }
#define DEV_GET_ARRAY(name, slot, kind, maxn)                               \
  void TRT_GUEST_ABI name(void* self, u32 start, u32 num, void** out) {    \
    get_array(as_dev(self), slot, start, num, out, kind, maxn, #name);      \
  }

DEV_SET_ARRAY(dev_vs_set_cb, 7, 14)        // 3  VSSetConstantBuffers
DEV_SET_ARRAY(dev_ps_set_sr, 8, 128)       // 4  PSSetShaderResources
void TRT_GUEST_ABI dev_ps_set_shader(void* s, void* ps) {  // 5
  set_shader(as_dev(s), 9, ps, "PSSetShader");
}
DEV_SET_ARRAY(dev_ps_set_samplers, 10, 16) // 6
void TRT_GUEST_ABI dev_vs_set_shader(void* s, void* vs) {  // 7
  set_shader(as_dev(s), 11, vs, "VSSetShader");
}
void TRT_GUEST_ABI dev_draw_indexed(void* s, u32 n, u32 start, i32 base) {  // 8
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 12)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, u32, i32);
    ((fn)f)(d->host_ctx, n, start, base);
  } else named_log("DrawIndexed", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_draw(void* s, u32 n, u32 start) {  // 9
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 13)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, u32);
    ((fn)f)(d->host_ctx, n, start);
  } else named_log("Draw", "no host context slot (dropped)");
}
DEV_SET_ARRAY(dev_ps_set_cb, 16, 14)       // 10
void TRT_GUEST_ABI dev_ia_set_layout(void* s, void* layout) {  // 11
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 17)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*);
    ((fn)f)(d->host_ctx, unwrap(layout));
  } else named_log("IASetInputLayout", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_ia_set_vbs(void* s, u32 start, u32 num,  // 12
                                  void* const* bufs, const u32* strides,
                                  const u32* offsets) {
  Device* d = as_dev(s);
  if (num > 32) num = 32;  // D3D10.1 allows 32; host validates the rest
  void* tmp[32];
  for (u32 i = 0; i < num; ++i) tmp[i] = bufs ? unwrap(bufs[i]) : nullptr;
  if (void* f = host_slot(d->host_ctx, 18)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, u32, void* const*,
                                     const u32*, const u32*);
    ((fn)f)(d->host_ctx, start, num, num ? tmp : nullptr, strides, offsets);
  } else named_log("IASetVertexBuffers", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_ia_set_ib(void* s, void* buf, u32 fmt, u32 off) {  // 13
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 19)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, u32, u32);
    ((fn)f)(d->host_ctx, unwrap(buf), fmt, off);
  } else named_log("IASetIndexBuffer", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_draw_indexed_inst(void* s, u32 n, u32 inst,  // 14
                                         u32 start, i32 base, u32 inst_start) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 20)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, u32, u32, i32, u32);
    ((fn)f)(d->host_ctx, n, inst, start, base, inst_start);
  } else named_log("DrawIndexedInstanced", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_draw_inst(void* s, u32 n, u32 inst, u32 start,  // 15
                                 u32 inst_start) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 21)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32);
    ((fn)f)(d->host_ctx, n, inst, start, inst_start);
  } else named_log("DrawInstanced", "no host context slot (dropped)");
}
DEV_SET_ARRAY(dev_gs_set_cb, 22, 14)       // 16
void TRT_GUEST_ABI dev_gs_set_shader(void* s, void* gs) {  // 17
  set_shader(as_dev(s), 23, gs, "GSSetShader");
}
void TRT_GUEST_ABI dev_ia_set_topo(void* s, u32 topo) {  // 18
  // Topology values equal D3D11's (incl. *_ADJ and patchlists 33..64).
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 24)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32);
    ((fn)f)(d->host_ctx, topo);
  } else named_log("IASetPrimitiveTopology", "no host context slot (dropped)");
}
DEV_SET_ARRAY(dev_vs_set_sr, 25, 128)      // 19
DEV_SET_ARRAY(dev_vs_set_samplers, 26, 16) // 20
void TRT_GUEST_ABI dev_set_predication(void* s, void* pred, i32 value) {  // 21
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 30)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, i32);
    ((fn)f)(d->host_ctx, unwrap(pred), value);
  } else named_log("SetPredication", "no host context slot (dropped)");
}
DEV_SET_ARRAY(dev_gs_set_sr, 31, 128)      // 22
DEV_SET_ARRAY(dev_gs_set_samplers, 32, 16) // 23
void TRT_GUEST_ABI dev_om_set_rts(void* s, u32 num, void* const* rtvs,  // 24
                                  void* dsv) {
  Device* d = as_dev(s);
  if (num > 8) num = 8;
  void* tmp[8];
  for (u32 i = 0; i < num; ++i) tmp[i] = rtvs ? unwrap(rtvs[i]) : nullptr;
  if (void* f = host_slot(d->host_ctx, 33)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, void* const*, void*);
    ((fn)f)(d->host_ctx, num, num ? tmp : nullptr, unwrap(dsv));
  } else named_log("OMSetRenderTargets", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_om_set_blend(void* s, void* state,  // 25
                                    const float* factor, u32 mask) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 35)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, const float*, u32);
    ((fn)f)(d->host_ctx, unwrap(state), factor, mask);
  } else named_log("OMSetBlendState", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_om_set_dss(void* s, void* state, u32 stencil) {  // 26
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 36)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, u32);
    ((fn)f)(d->host_ctx, unwrap(state), stencil);
  } else named_log("OMSetDepthStencilState", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_so_set_targets(void* s, u32 num, void* const* bufs,  // 27
                                      const u32* offsets) {
  Device* d = as_dev(s);
  if (num > 4) num = 4;
  void* tmp[4];
  for (u32 i = 0; i < num; ++i) {
    tmp[i] = bufs ? unwrap(bufs[i]) : nullptr;
    // D3D11 SOSetTargets has no offsets; remember the guest's so
    // SOGetTargets can return them verbatim.
    d->so_offsets[i] = offsets ? offsets[i] : 0;
  }
  if (void* f = host_slot(d->host_ctx, 37)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, void* const*, const u32*);
    ((fn)f)(d->host_ctx, num, num ? tmp : nullptr, offsets);
  } else named_log("SOSetTargets", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_draw_auto(void* s) {  // 28
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 38)) {
    using fn = void (TRT_GUEST_ABI*)(void*);
    ((fn)f)(d->host_ctx);
  } else named_log("DrawAuto", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_rs_set_state(void* s, void* state) {  // 29
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 43)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*);
    ((fn)f)(d->host_ctx, unwrap(state));
  } else named_log("RSSetState", "no host context slot (dropped)");
}
// D3D10_VIEWPORT is int-based; D3D11_VIEWPORT is all-float.
struct Vp10 { i32 x, y; u32 w, h; float min_d, max_d; };
struct Vp11 { float x, y, w, h, min_d, max_d; };
void TRT_GUEST_ABI dev_rs_set_viewports(void* s, u32 num, const Vp10* vps) {  // 30
  Device* d = as_dev(s);
  if (num > 16) num = 16;
  Vp11 tmp[16];
  for (u32 i = 0; i < num; ++i) {
    Vp10 v = vps ? vps[i] : Vp10{};
    tmp[i] = {(float)v.x, (float)v.y, (float)v.w, (float)v.h, v.min_d,
              v.max_d};
  }
  if (void* f = host_slot(d->host_ctx, 44)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, const Vp11*);
    ((fn)f)(d->host_ctx, num, num ? tmp : nullptr);
  } else named_log("RSSetViewports", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_rs_set_scissors(void* s, u32 num, const void* rects) {  // 31
  Device* d = as_dev(s);
  if (num > 16) num = 16;
  if (void* f = host_slot(d->host_ctx, 45)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, const void*);
    ((fn)f)(d->host_ctx, num, rects);  // RECT layout identical
  } else named_log("RSSetScissorRects", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_copy_sub(void* s, void* dst, u32 dst_sub, u32 x,  // 32
                                u32 y, u32 z, void* src, u32 src_sub,
                                const void* box) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 46)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, u32, u32, u32, u32, void*,
                                     u32, const void*);
    ((fn)f)(d->host_ctx, unwrap(dst), dst_sub, x, y, z, unwrap(src), src_sub,
            box);
  } else named_log("CopySubresourceRegion", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_copy_res(void* s, void* dst, void* src) {  // 33
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 47)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, void*);
    ((fn)f)(d->host_ctx, unwrap(dst), unwrap(src));
  } else named_log("CopyResource", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_update_sub(void* s, void* res, u32 sub,  // 34
                                  const void* box, const void* data,
                                  u32 row_pitch, u32 depth_pitch) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 48)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, u32, const void*,
                                     const void*, u32, u32);
    ((fn)f)(d->host_ctx, unwrap(res), sub, box, data, row_pitch, depth_pitch);
  } else named_log("UpdateSubresource", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_clear_rtv(void* s, void* rtv, const float* color) {  // 35
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 50)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, const float*);
    ((fn)f)(d->host_ctx, unwrap(rtv), color);
  } else named_log("ClearRenderTargetView", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_clear_dsv(void* s, void* dsv, u32 flags, float depth,  // 36
                                 u8 stencil) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 53)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, u32, float, u8);
    ((fn)f)(d->host_ctx, unwrap(dsv), flags, depth, stencil);
  } else named_log("ClearDepthStencilView", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_generate_mips(void* s, void* srv) {  // 37
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 54)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*);
    ((fn)f)(d->host_ctx, unwrap(srv));
  } else named_log("GenerateMips", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_resolve_sub(void* s, void* dst, u32 dst_sub,  // 38
                                   void* src, u32 src_sub, u32 fmt) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 57)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void*, u32, void*, u32, u32);
    ((fn)f)(d->host_ctx, unwrap(dst), dst_sub, unwrap(src), src_sub, fmt);
  } else named_log("ResolveSubresource", "no host context slot (dropped)");
}

DEV_GET_ARRAY(dev_vs_get_cb, 72, Kind::Buffer, 14)        // 39
DEV_GET_ARRAY(dev_ps_get_sr, 73, Kind::SRV, 128)          // 40
void TRT_GUEST_ABI dev_ps_get_shader(void* s, void** out) {  // 41
  get_shader(as_dev(s), 74, out, Kind::PS, "PSGetShader");
}
DEV_GET_ARRAY(dev_ps_get_samplers, 75, Kind::Sampler, 16) // 42
void TRT_GUEST_ABI dev_vs_get_shader(void* s, void** out) {  // 43
  get_shader(as_dev(s), 76, out, Kind::VS, "VSGetShader");
}
DEV_GET_ARRAY(dev_ps_get_cb, 77, Kind::Buffer, 14)        // 44
void TRT_GUEST_ABI dev_ia_get_layout(void* s, void** out) {  // 45
  if (!out) return;
  *out = nullptr;
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 78)) {
    void* host = nullptr;
    using fn = void (TRT_GUEST_ABI*)(void*, void**);
    ((fn)f)(d->host_ctx, &host);
    if (host) *out = wrap_adopt(d, Kind::Layout, host, nullptr, 0);
  } else named_log("IAGetInputLayout", "no host context slot (null)");
}
void TRT_GUEST_ABI dev_ia_get_vbs(void* s, u32 start, u32 num, void** bufs,  // 46
                                  u32* strides, u32* offsets) {
  Device* d = as_dev(s);
  if (num > 32) num = 32;
  void* tmp[32] = {};
  if (void* f = host_slot(d->host_ctx, 79)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, u32, void**, u32*, u32*);
    ((fn)f)(d->host_ctx, start, num, bufs ? tmp : nullptr, strides, offsets);
  } else named_log("IAGetVertexBuffers", "no host context slot (nulls)");
  if (bufs)
    for (u32 i = 0; i < num; ++i)
      bufs[i] = tmp[i] ? wrap_adopt(d, Kind::Buffer, tmp[i], nullptr, 0)
                       : nullptr;
}
void TRT_GUEST_ABI dev_ia_get_ib(void* s, void** buf, u32* fmt, u32* off) {  // 47
  Device* d = as_dev(s);
  void* host = nullptr;
  if (void* f = host_slot(d->host_ctx, 80)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void**, u32*, u32*);
    ((fn)f)(d->host_ctx, buf ? &host : nullptr, fmt, off);
  } else named_log("IAGetIndexBuffer", "no host context slot (null)");
  if (buf) *buf = host ? wrap_adopt(d, Kind::Buffer, host, nullptr, 0) : nullptr;
}
DEV_GET_ARRAY(dev_gs_get_cb, 81, Kind::Buffer, 14)        // 48
void TRT_GUEST_ABI dev_gs_get_shader(void* s, void** out) {  // 49
  get_shader(as_dev(s), 82, out, Kind::GS, "GSGetShader");
}
void TRT_GUEST_ABI dev_ia_get_topo(void* s, u32* topo) {  // 50
  if (!topo) return;
  *topo = 0;
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 83)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32*);
    ((fn)f)(d->host_ctx, topo);
  } else named_log("IAGetPrimitiveTopology", "no host context slot (0)");
}
DEV_GET_ARRAY(dev_vs_get_sr, 84, Kind::SRV, 128)          // 51
DEV_GET_ARRAY(dev_vs_get_samplers, 85, Kind::Sampler, 16) // 52
void TRT_GUEST_ABI dev_get_predication(void* s, void** pred, i32* value) {  // 53
  Device* d = as_dev(s);
  void* host = nullptr;
  if (void* f = host_slot(d->host_ctx, 86)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void**, i32*);
    ((fn)f)(d->host_ctx, pred ? &host : nullptr, value);
  } else named_log("GetPredication", "no host context slot (null)");
  if (pred)
    *pred = host ? wrap_adopt(d, Kind::Predicate, host, nullptr, 0, 5)
                 : nullptr;
}
DEV_GET_ARRAY(dev_gs_get_sr, 87, Kind::SRV, 128)          // 54
DEV_GET_ARRAY(dev_gs_get_samplers, 88, Kind::Sampler, 16) // 55
void TRT_GUEST_ABI dev_om_get_rts(void* s, u32 num, void** rtvs, void** dsv) {  // 56
  Device* d = as_dev(s);
  if (num > 8) num = 8;
  void* tmp[8] = {};
  void* host_dsv = nullptr;
  if (void* f = host_slot(d->host_ctx, 89)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, void**, void**);
    ((fn)f)(d->host_ctx, num, rtvs ? tmp : nullptr, dsv ? &host_dsv : nullptr);
  } else named_log("OMGetRenderTargets", "no host context slot (nulls)");
  if (rtvs)
    for (u32 i = 0; i < num; ++i)
      rtvs[i] = tmp[i] ? wrap_adopt(d, Kind::RTV, tmp[i], nullptr, 0)
                       : nullptr;
  if (dsv)
    *dsv = host_dsv ? wrap_adopt(d, Kind::DSV, host_dsv, nullptr, 0) : nullptr;
}
void get_state_obj(Device* d, int slot, void** out, Kind kind,
                   const char* what) {
  if (!out) return;
  *out = nullptr;
  if (void* f = host_slot(d->host_ctx, slot)) {
    void* host = nullptr;
    using fn = void (TRT_GUEST_ABI*)(void*, void**);
    ((fn)f)(d->host_ctx, &host);
    if (host) *out = wrap_adopt(d, kind, host, nullptr, 0);
  } else named_log(what, "no host context slot (null)");
}
void TRT_GUEST_ABI dev_om_get_blend(void* s, void** state, float* factor,  // 57
                                    u32* mask) {
  Device* d = as_dev(s);
  void* host = nullptr;
  if (void* f = host_slot(d->host_ctx, 91)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void**, float*, u32*);
    ((fn)f)(d->host_ctx, state ? &host : nullptr, factor, mask);
  } else named_log("OMGetBlendState", "no host context slot (null)");
  if (state)
    *state = host ? wrap_adopt(d, Kind::Blend, host, nullptr, 0) : nullptr;
}
void TRT_GUEST_ABI dev_om_get_dss(void* s, void** state, u32* stencil) {  // 58
  Device* d = as_dev(s);
  void* host = nullptr;
  if (void* f = host_slot(d->host_ctx, 92)) {
    using fn = void (TRT_GUEST_ABI*)(void*, void**, u32*);
    ((fn)f)(d->host_ctx, state ? &host : nullptr, stencil);
  } else named_log("OMGetDepthStencilState", "no host context slot (null)");
  if (state)
    *state = host ? wrap_adopt(d, Kind::DepthStencil, host, nullptr, 0)
                  : nullptr;
}
void TRT_GUEST_ABI dev_so_get_targets(void* s, u32 num, void** bufs,  // 59
                                      u32* offsets) {
  Device* d = as_dev(s);
  if (num > 4) num = 4;
  void* tmp[4] = {};
  if (void* f = host_slot(d->host_ctx, 93)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32, void**);
    ((fn)f)(d->host_ctx, num, bufs ? tmp : nullptr);
  } else named_log("SOGetTargets", "no host context slot (nulls)");
  if (bufs)
    for (u32 i = 0; i < num; ++i)
      bufs[i] = tmp[i] ? wrap_adopt(d, Kind::Buffer, tmp[i], nullptr, 0)
                       : nullptr;
  if (offsets)
    for (u32 i = 0; i < num; ++i) offsets[i] = d->so_offsets[i];
}
void TRT_GUEST_ABI dev_rs_get_state(void* s, void** state) {  // 60
  get_state_obj(as_dev(s), 94, state, Kind::Raster, "RSGetState");
}
void TRT_GUEST_ABI dev_rs_get_viewports(void* s, u32* num, Vp10* vps) {  // 61
  if (!num) return;
  Device* d = as_dev(s);
  u32 want = *num;
  if (want > 16) want = 16;
  Vp11 tmp[16];
  u32 n = want;
  if (void* f = host_slot(d->host_ctx, 95)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32*, Vp11*);
    ((fn)f)(d->host_ctx, &n, vps ? tmp : nullptr);
  } else {
    named_log("RSGetViewports", "no host context slot (0)");
    n = 0;
  }
  *num = n;
  if (vps) {
    u32 fill = n < want ? n : want;
    for (u32 i = 0; i < fill; ++i) {
      vps[i].x = (i32)(tmp[i].x + (tmp[i].x >= 0 ? 0.5f : -0.5f));
      vps[i].y = (i32)(tmp[i].y + (tmp[i].y >= 0 ? 0.5f : -0.5f));
      vps[i].w = (u32)(tmp[i].w + 0.5f);
      vps[i].h = (u32)(tmp[i].h + 0.5f);
      vps[i].min_d = tmp[i].min_d;
      vps[i].max_d = tmp[i].max_d;
    }
  }
}
void TRT_GUEST_ABI dev_rs_get_scissors(void* s, u32* num, void* rects) {  // 62
  if (!num) return;
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 96)) {
    using fn = void (TRT_GUEST_ABI*)(void*, u32*, void*);
    ((fn)f)(d->host_ctx, num, rects);
  } else {
    named_log("RSGetScissorRects", "no host context slot (0)");
    *num = 0;
  }
}
int TRT_GUEST_ABI dev_get_removed_reason(void* s) {  // 63
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_dev, 39)) {
    using fn = int (TRT_GUEST_ABI*)(void*);
    return ((fn)f)(d->host_dev);
  }
  named_log("GetDeviceRemovedReason (no host slot)", "E_NOTIMPL");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI dev_set_exception_mode(void* s, u32 flags) {  // 64
  (void)s;
  if (flags == 0) return kS_OK;
  named_log("SetExceptionMode(nonzero)", "E_NOTIMPL (no D3D10 exception mode on host)");
  return kE_NOTIMPL;
}
u32 TRT_GUEST_ABI dev_get_exception_mode(void* s) { (void)s; return 0; }  // 65
int TRT_GUEST_ABI dev_get_private(void* s, const void* guid, u32* size,  // 66
                                  void* data) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_dev, 34)) {
    using fn = int (TRT_GUEST_ABI*)(void*, const void*, u32*, void*);
    return ((fn)f)(d->host_dev, guid, size, data);
  }
  named_log("Device::GetPrivateData (no host slot)", "E_NOTIMPL");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI dev_set_private(void* s, const void* guid, u32 size,  // 67
                                  const void* data) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_dev, 35)) {
    using fn = int (TRT_GUEST_ABI*)(void*, const void*, u32, const void*);
    return ((fn)f)(d->host_dev, guid, size, data);
  }
  named_log("Device::SetPrivateData (no host slot)", "E_NOTIMPL");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI dev_set_private_iface(void* s, const void* guid,  // 68
                                        void* iface) {
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_dev, 36)) {
    using fn = int (TRT_GUEST_ABI*)(void*, const void*, void*);
    return ((fn)f)(d->host_dev, guid, iface);
  }
  named_log("Device::SetPrivateDataInterface (no host slot)", "E_NOTIMPL");
  return kE_NOTIMPL;
}
void TRT_GUEST_ABI dev_clear_state(void* s) {  // 69
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 110)) {
    using fn = void (TRT_GUEST_ABI*)(void*);
    ((fn)f)(d->host_ctx);
  } else named_log("ClearState", "no host context slot (dropped)");
}
void TRT_GUEST_ABI dev_flush(void* s) {  // 70
  Device* d = as_dev(s);
  if (void* f = host_slot(d->host_ctx, 111)) {
    using fn = void (TRT_GUEST_ABI*)(void*);
    ((fn)f)(d->host_ctx);
  } else named_log("Flush", "no host context slot (dropped)");
}
#undef DEV_SET_ARRAY
#undef DEV_GET_ARRAY

// Create* slots 71..100. ppOut may be null (validate-only): still call
// the host, release the result, return its HRESULT.
int create_wrap(Device* d, int dev_slot, const void* host_desc,
                const void* init_data, bool has_init, Kind kind,
                const void* guest_desc, u32 guest_desc_len, void** out,
                const char* what, u32 aux = 0) {
  if (out) *out = nullptr;
  void* f = host_slot(d->host_dev, dev_slot);
  if (!f) {
    named_log(what, "E_NOTIMPL (no host device slot)");
    return kE_NOTIMPL;
  }
  void* host = nullptr;
  int hr;
  if (has_init) {
    using fn = int (TRT_GUEST_ABI*)(void*, const void*, const void*, void**);
    hr = ((fn)f)(d->host_dev, host_desc, init_data, &host);
  } else {
    using fn = int (TRT_GUEST_ABI*)(void*, const void*, void**);
    hr = ((fn)f)(d->host_dev, host_desc, &host);
  }
  if (hr < 0) return hr;
  if (!host) {
    named_log(what, "E_NOTIMPL (host returned success with null object)");
    return kE_NOTIMPL;
  }
  if (!out) {  // validate-only
    host_release(host);
    return hr;
  }
  *out = wrap_adopt(d, kind, host, guest_desc, guest_desc_len, aux);
  return hr;
}

int TRT_GUEST_ABI dev_create_buffer(void* s, const u32* desc,  // 71
                                    const void* init, void** out) {
  if (!desc) return kE_INVALIDARG;
  // D3D11_BUFFER_DESC = D3D10 desc (24B) + StructureByteStride.
  u32 host_desc[7] = {};
  memcpy(host_desc, desc, 24);
  host_desc[6] = 0;
  return create_wrap(as_dev(s), 3, host_desc, init, true, Kind::Buffer,
                     desc, 24, out, "CreateBuffer");
}
int TRT_GUEST_ABI dev_create_tex1d(void* s, const void* desc,  // 72
                                   const void* init, void** out) {
  if (!desc) return kE_INVALIDARG;
  return create_wrap(as_dev(s), 4, desc, init, true, Kind::Tex1D, desc, 32,
                     out, "CreateTexture1D");
}
int TRT_GUEST_ABI dev_create_tex2d(void* s, const void* desc,  // 73
                                   const void* init, void** out) {
  if (!desc) return kE_INVALIDARG;
  return create_wrap(as_dev(s), 5, desc, init, true, Kind::Tex2D, desc, 40,
                     out, "CreateTexture2D");
}
int TRT_GUEST_ABI dev_create_tex3d(void* s, const void* desc,  // 74
                                   const void* init, void** out) {
  if (!desc) return kE_INVALIDARG;
  return create_wrap(as_dev(s), 6, desc, init, true, Kind::Tex3D, desc, 36,
                     out, "CreateTexture3D");
}

// SRV desc: dimension values and union layouts equal D3D11 for 0..10
// (10 = TEXTURECUBE_ARRAY, Device1 only).
int create_srv_impl(Device* d, void* res, const u32* desc, void** out,
                    bool is1) {
  u32 host_desc[8] = {};
  const u32* host_ptr = nullptr;
  if (desc) {
    u32 dim = desc[1];
    if (dim > (is1 ? 10u : 9u)) {
      named_log(is1 ? "CreateShaderResourceView1" : "CreateShaderResourceView",
                "E_INVALIDARG (view dimension out of D3D10 range)");
      return kE_INVALIDARG;
    }
    memcpy(host_desc, desc, 24);
    host_ptr = host_desc;
  }
  // create_wrap has no resource arg; do it inline.
  if (out) *out = nullptr;
  void* f = host_slot(d->host_dev, 7);
  if (!f) { named_log("CreateShaderResourceView", "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  void* host = nullptr;
  using fn = int (TRT_GUEST_ABI*)(void*, void*, const void*, void**);
  int hr = ((fn)f)(d->host_dev, unwrap(res), host_ptr, &host);
  if (hr < 0) return hr;
  if (!host) return kE_NOTIMPL;
  if (!out) { host_release(host); return hr; }
  *out = wrap_adopt(d, is1 ? Kind::SRV1 : Kind::SRV, host, desc,
                    desc ? 24 : 0);
  return hr;
}
int TRT_GUEST_ABI dev_create_srv(void* s, void* res, const u32* desc,  // 75
                                 void** out) {
  return create_srv_impl(as_dev(s), res, desc, out, false);
}
int TRT_GUEST_ABI dev_create_rtv(void* s, void* res, const u32* desc,  // 76
                                 void** out) {
  Device* d = as_dev(s);
  u32 host_desc[8] = {};
  const u32* host_ptr = nullptr;
  if (desc) {
    // D3D10_RTV_DIMENSION TEXTURE3D=7; D3D11 inserts TEXTURE2DMSARRAY
    // at 7, so TEXTURE3D=8 there. Remap 7->8, reject beyond.
    if (desc[1] > 7) {
      named_log("CreateRenderTargetView",
                "E_INVALIDARG (view dimension out of D3D10 range)");
      return kE_INVALIDARG;
    }
    memcpy(host_desc, desc, 24);
    if (host_desc[1] == 7) host_desc[1] = 8;
    host_ptr = host_desc;
  }
  if (out) *out = nullptr;
  void* f = host_slot(d->host_dev, 9);
  if (!f) { named_log("CreateRenderTargetView", "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  void* host = nullptr;
  using fn = int (TRT_GUEST_ABI*)(void*, void*, const void*, void**);
  int hr = ((fn)f)(d->host_dev, unwrap(res), host_ptr, &host);
  if (hr < 0) return hr;
  if (!host) return kE_NOTIMPL;
  if (!out) { host_release(host); return hr; }
  *out = wrap_adopt(d, Kind::RTV, host, desc, desc ? 24 : 0);
  return hr;
}
int TRT_GUEST_ABI dev_create_dsv(void* s, void* res, const u32* desc,  // 77
                                 void** out) {
  Device* d = as_dev(s);
  u32 host_desc[8] = {};
  const u32* host_ptr = nullptr;
  if (desc) {
    if (desc[1] > 6) {
      named_log("CreateDepthStencilView",
                "E_INVALIDARG (view dimension out of D3D10 range)");
      return kE_INVALIDARG;
    }
    // D3D11_DSV_DESC inserts Flags after ViewDimension.
    host_desc[0] = desc[0];
    host_desc[1] = desc[1];
    host_desc[2] = 0;  // Flags
    memcpy(host_desc + 3, desc + 2, 16);
    host_ptr = host_desc;
  }
  if (out) *out = nullptr;
  void* f = host_slot(d->host_dev, 10);
  if (!f) { named_log("CreateDepthStencilView", "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  void* host = nullptr;
  using fn = int (TRT_GUEST_ABI*)(void*, void*, const void*, void**);
  int hr = ((fn)f)(d->host_dev, unwrap(res), host_ptr, &host);
  if (hr < 0) return hr;
  if (!host) return kE_NOTIMPL;
  if (!out) { host_release(host); return hr; }
  *out = wrap_adopt(d, Kind::DSV, host, desc, desc ? 24 : 0);
  return hr;
}
int TRT_GUEST_ABI dev_create_layout(void* s, const void* elems, u32 num,  // 78
                                    const void* bytecode, size_t len,
                                    void** out) {
  Device* d = as_dev(s);
  if ((num && !elems) || !bytecode || !len) return kE_INVALIDARG;
  if (out) *out = nullptr;
  void* f = host_slot(d->host_dev, 11);
  if (!f) { named_log("CreateInputLayout", "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  void* host = nullptr;
  using fn = int (TRT_GUEST_ABI*)(void*, const void*, u32, const void*,
                                  size_t, void**);
  int hr = ((fn)f)(d->host_dev, elems, num, bytecode, len, &host);
  if (hr < 0) return hr;
  if (!host) return kE_NOTIMPL;
  if (!out) { host_release(host); return hr; }
  *out = wrap_adopt(d, Kind::Layout, host, nullptr, 0);
  return hr;
}
int create_shader_impl(Device* d, int slot, const void* bytecode, size_t len,
                       Kind kind, void** out, const char* what) {
  if (!bytecode || !len) return kE_INVALIDARG;
  if (out) *out = nullptr;
  void* f = host_slot(d->host_dev, slot);
  if (!f) { named_log(what, "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  void* host = nullptr;
  using fn = int (TRT_GUEST_ABI*)(void*, const void*, size_t, void*, void**);
  int hr = ((fn)f)(d->host_dev, bytecode, len, nullptr, &host);
  if (hr < 0) return hr;
  if (!host) return kE_NOTIMPL;
  if (!out) { host_release(host); return hr; }
  *out = wrap_adopt(d, kind, host, nullptr, 0);
  return hr;
}
int TRT_GUEST_ABI dev_create_vs(void* s, const void* bc, size_t len,  // 79
                                void** out) {
  return create_shader_impl(as_dev(s), 12, bc, len, Kind::VS, out,
                            "CreateVertexShader");
}
int TRT_GUEST_ABI dev_create_gs(void* s, const void* bc, size_t len,  // 80
                                void** out) {
  return create_shader_impl(as_dev(s), 13, bc, len, Kind::GS, out,
                            "CreateGeometryShader");
}
int TRT_GUEST_ABI dev_create_gs_so(void* s, const void* bc, size_t len,  // 81
                                   const void* decl, u32 num_entries,
                                   u32 stride, void** out) {
  Device* d = as_dev(s);
  if (!bc || !len) return kE_INVALIDARG;
  if (out) *out = nullptr;
  void* f = host_slot(d->host_dev, 14);
  if (!f) { named_log("CreateGeometryShaderWithStreamOutput", "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  // D3D10_SO_NO_RASTERIZED_STREAM (0xffffffff) in the stride arg means
  // no rasterization; D3D11 spells that rasterizedStream=0xffffffff.
  u32 strides[1] = {stride};
  u32 rasterized = 0;
  if (stride == 0xffffffffu) { strides[0] = 0; rasterized = 0xffffffffu; }
  void* host = nullptr;
  using fn = int (TRT_GUEST_ABI*)(void*, const void*, size_t, const void*,
                                  u32, const u32*, u32, u32, void*, void**);
  int hr = ((fn)f)(d->host_dev, bc, len, decl, num_entries, strides, 1,
                   rasterized, nullptr, &host);
  if (hr < 0) return hr;
  if (!host) return kE_NOTIMPL;
  if (!out) { host_release(host); return hr; }
  *out = wrap_adopt(d, Kind::GS, host, nullptr, 0);
  return hr;
}
int TRT_GUEST_ABI dev_create_ps(void* s, const void* bc, size_t len,  // 82
                                void** out) {
  return create_shader_impl(as_dev(s), 15, bc, len, Kind::PS, out,
                            "CreatePixelShader");
}
int TRT_GUEST_ABI dev_create_blend(void* s, const u8* desc, void** out) {  // 83
  if (!desc) return kE_INVALIDARG;
  // D3D10_BLEND_DESC (68B) -> D3D11_BLEND_DESC (264B). Blend factor/op
  // enum values are equal.
  u32 host_desc[66] = {};
  memcpy(host_desc, desc, 4);  // AlphaToCoverageEnable
  const u32* enable = reinterpret_cast<const u32*>(desc + 4);
  const u8* mask = desc + 60;
  bool independent = false;
  for (int i = 1; i < 8; ++i)
    if (enable[i] != enable[0] || mask[i] != mask[0]) independent = true;
  host_desc[1] = independent ? 1 : 0;
  for (int i = 0; i < 8; ++i) {
    u32* rt = host_desc + 2 + i * 8;
    rt[0] = enable[i];
    memcpy(rt + 1, desc + 36, 24);  // shared Src..BlendOpAlpha
    rt[7] = mask[i];
  }
  return create_wrap(as_dev(s), 20, host_desc, nullptr, false, Kind::Blend,
                     desc, 68, out, "CreateBlendState");
}
int TRT_GUEST_ABI dev_create_dss(void* s, const void* desc, void** out) {  // 84
  if (!desc) return kE_INVALIDARG;
  return create_wrap(as_dev(s), 21, desc, nullptr, false,
                     Kind::DepthStencil, desc, 52, out,
                     "CreateDepthStencilState");
}
int TRT_GUEST_ABI dev_create_raster(void* s, const void* desc, void** out) {  // 85
  if (!desc) return kE_INVALIDARG;
  // D3D11 desc = D3D10 desc (40B) + ForcedSampleCount.
  u32 host_desc[11] = {};
  memcpy(host_desc, desc, 40);
  host_desc[10] = 0;
  return create_wrap(as_dev(s), 22, host_desc, nullptr, false, Kind::Raster,
                     desc, 40, out, "CreateRasterizerState");
}
int TRT_GUEST_ABI dev_create_sampler(void* s, const void* desc, void** out) {  // 86
  if (!desc) return kE_INVALIDARG;
  return create_wrap(as_dev(s), 23, desc, nullptr, false, Kind::Sampler,
                     desc, 52, out, "CreateSamplerState");
}
int TRT_GUEST_ABI dev_create_query(void* s, const u32* desc, void** out) {  // 87
  if (!desc) return kE_INVALIDARG;
  return create_wrap(as_dev(s), 24, desc, nullptr, false, Kind::Query,
                     desc, 8, out, "CreateQuery", desc[0]);
}
int TRT_GUEST_ABI dev_create_predicate(void* s, const u32* desc, void** out) {  // 88
  if (!desc) return kE_INVALIDARG;
  return create_wrap(as_dev(s), 25, desc, nullptr, false, Kind::Predicate,
                     desc, 8, out, "CreatePredicate", desc[0]);
}
int TRT_GUEST_ABI dev_create_counter(void* s, const void* desc, void** out) {  // 89
  (void)s; (void)desc;
  if (out) *out = nullptr;
  named_log("CreateCounter", "E_NOTIMPL (host counters not exposed)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI dev_check_format(void* s, u32 fmt, u32* flags) {  // 90
  if (!flags) return kE_INVALIDARG;
  Device* d = as_dev(s);
  void* f = host_slot(d->host_dev, 29);
  if (!f) { named_log("CheckFormatSupport", "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  using fn = int (TRT_GUEST_ABI*)(void*, u32, u32*);
  int hr = ((fn)f)(d->host_dev, fmt, flags);
  // Low bits equal D3D11_FORMAT_SUPPORT; mask off anything past the
  // D3D10-known range (BACK_BUFFER_CAST 0x1000000 is the top bit).
  if (hr >= 0) *flags &= 0x01ffffffu;
  return hr;
}
int TRT_GUEST_ABI dev_check_msaa(void* s, u32 fmt, u32 samples, u32* num) {  // 91
  if (!num) return kE_INVALIDARG;
  Device* d = as_dev(s);
  void* f = host_slot(d->host_dev, 30);
  if (!f) { named_log("CheckMultisampleQualityLevels", "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  using fn = int (TRT_GUEST_ABI*)(void*, u32, u32, u32*);
  return ((fn)f)(d->host_dev, fmt, samples, num);
}
void TRT_GUEST_ABI dev_check_counter_info(void* s, void* info) {  // 92
  (void)s;
  // Zeroed = no counters, which is truthful here. D3D10_COUNTER_INFO
  // is {LargestCounter, NumSimultaneousCounters,
  // NumDetectableParallelUnits, char szName[32]} = 44 bytes.
  if (info) memset(info, 0, 44);
  named_log("CheckCounterInfo", "zeroed (no counters exposed)");
}
int TRT_GUEST_ABI dev_check_counter(void* s, const void* desc, u32* type,  // 93
                                    u32* active, char* name, u32* name_len,
                                    char* units, u32* units_len, char* desc_out,
                                    u32* desc_len) {
  (void)s; (void)desc; (void)type; (void)active; (void)name;
  (void)name_len; (void)units; (void)units_len; (void)desc_out;
  (void)desc_len;
  named_log("CheckCounter", "E_NOTIMPL (host counters not exposed)");
  return kE_NOTIMPL;
}
u32 TRT_GUEST_ABI dev_get_creation_flags(void* s) {  // 94
  return as_dev(s)->flags;
}
int TRT_GUEST_ABI dev_open_shared(void* s, void* handle, const void* riid,  // 95
                                  void** out) {
  Device* d = as_dev(s);
  if (!out) return kE_INVALIDARG;
  *out = nullptr;
  // Only the two host IIDs verified for this slice are translated;
  // other D3D10 resource IIDs named-fail rather than guessing GUIDs.
  Guid host_iid;
  Kind kind;
  if (guid_9b(riid, 0x04)) {        // ID3D10Texture2D
    host_iid = kIidD3D11Texture2D; kind = Kind::Tex2D;
  } else if (guid_9b(riid, 0x01)) { // ID3D10Resource
    host_iid = kIidD3D11Resource; kind = Kind::Tex2D;
  } else {
    named_log("OpenSharedResource(riid)", "E_NOINTERFACE (only Texture2D/Resource mapped in slice 1)");
    return kE_NOINTERFACE;
  }
  void* f = host_slot(d->host_dev, 28);
  if (!f) { named_log("OpenSharedResource", "E_NOTIMPL (no host slot)"); return kE_NOTIMPL; }
  u8 iid_bytes[16];
  guid_write(iid_bytes, host_iid);
  void* host = nullptr;
  using fn = int (TRT_GUEST_ABI*)(void*, void*, const void*, void**);
  int hr = ((fn)f)(d->host_dev, handle, iid_bytes, &host);
  if (hr < 0) return hr;
  if (!host) return kE_NOTIMPL;
  if (guid_9b(riid, 0x01)) {
    // Resource: kind from the host object itself.
    if (void* gt = host_slot(host, 7)) {
      using gfn = u32 (TRT_GUEST_ABI*)(void*);
      switch (((gfn)gt)(host)) {
        case 1: kind = Kind::Buffer; break;
        case 2: kind = Kind::Tex1D; break;
        case 4: kind = Kind::Tex3D; break;
        default: kind = Kind::Tex2D; break;
      }
    }
  }
  *out = wrap_adopt(d, kind, host, nullptr, 0);
  return hr;
}
void TRT_GUEST_ABI dev_set_text_filter(void* s, u32 w, u32 h) {  // 96
  // No host equivalent; stored-only so Get returns what was set.
  as_dev(s)->text_w = w;
  as_dev(s)->text_h = h;
}
void TRT_GUEST_ABI dev_get_text_filter(void* s, u32* w, u32* h) {  // 97
  if (w) *w = as_dev(s)->text_w;
  if (h) *h = as_dev(s)->text_h;
}
// Device1 slots 98..100.
int TRT_GUEST_ABI dev_create_srv1(void* s, void* res, const u32* desc,  // 98
                                  void** out) {
  return create_srv_impl(as_dev(s), res, desc, out, true);
}
int TRT_GUEST_ABI dev_create_blend1(void* s, const void* desc, void** out) {  // 99
  if (!desc) return kE_INVALIDARG;
  // D3D10_BLEND_DESC1 layout is identical to D3D11_BLEND_DESC (264B).
  return create_wrap(as_dev(s), 20, desc, nullptr, false, Kind::Blend1,
                     desc, 264, out, "CreateBlendState1");
}
u32 TRT_GUEST_ABI dev_get_feature_level(void* s) {  // 100
  return as_dev(s)->level;
}

// ---- IDXGIDevice sub-object ----
Device* dxgi_dev(void* self) { return static_cast<DxgiSub*>(self)->dev; }
int TRT_GUEST_ABI dxgi_qi(void* self, const void* riid, void** out) {
  if (!out) return kE_INVALIDARG;
  *out = nullptr;
  Device* d = dxgi_dev(self);
  if (guid_eq(riid, 0x54ec77fau, 0x1377, 0x44e6, 0x8c, 0x32, 0x88, 0xfd,
              0x5f, 0x44, 0xc8, 0x4c)) {
    dev_addref(d);
    *out = &d->dxgi;
    return kS_OK;
  }
  // Everything else routes through the device QI (identity: QI back to
  // ID3D10Device returns the device wrapper, IUnknown likewise).
  return dev_qi(d, riid, out);
}
u32 TRT_GUEST_ABI dxgi_addref(void* self) { return dev_addref(dxgi_dev(self)); }
u32 TRT_GUEST_ABI dxgi_release(void* self) { return dev_release(dxgi_dev(self)); }

// Forward to the host's IDXGIDevice when it QIs; else named-fail.
void* host_dxgi(Device* d) {
  void* f = host_slot(d->host_dev, 0);
  if (!f) return nullptr;
  u8 iid[16];
  Guid g{0x54ec77fau, 0x1377, 0x44e6,
         {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
  guid_write(iid, g);
  void* out = nullptr;
  if (((fn_qi)f)(d->host_dev, iid, &out) >= 0) return out;
  return nullptr;
}
int TRT_GUEST_ABI dxgi_set_private(void* self, const void* guid, u32 size,  // 3
                                   const void* data) {
  Device* d = dxgi_dev(self);
  if (void* hd = host_dxgi(d)) {
    int hr = kE_NOTIMPL;
    if (void* f = host_slot(hd, 3)) {
      using fn = int (TRT_GUEST_ABI*)(void*, const void*, u32, const void*);
      hr = ((fn)f)(hd, guid, size, data);
    }
    host_release(hd);
    return hr;
  }
  // GUID namespace is shared with the device's private data; comment in
  // the brief: acceptable fallback, still the host's own store.
  return dev_set_private(d, guid, size, data);
}
int TRT_GUEST_ABI dxgi_set_private_iface(void* self, const void* guid,  // 4
                                         void* iface) {
  Device* d = dxgi_dev(self);
  if (void* hd = host_dxgi(d)) {
    int hr = kE_NOTIMPL;
    if (void* f = host_slot(hd, 4)) {
      using fn = int (TRT_GUEST_ABI*)(void*, const void*, void*);
      hr = ((fn)f)(hd, guid, iface);
    }
    host_release(hd);
    return hr;
  }
  return dev_set_private_iface(d, guid, iface);
}
int TRT_GUEST_ABI dxgi_get_private(void* self, const void* guid, u32* size,  // 5
                                   void* data) {
  Device* d = dxgi_dev(self);
  if (void* hd = host_dxgi(d)) {
    int hr = kE_NOTIMPL;
    if (void* f = host_slot(hd, 5)) {
      using fn = int (TRT_GUEST_ABI*)(void*, const void*, u32*, void*);
      hr = ((fn)f)(hd, guid, size, data);
    }
    host_release(hd);
    return hr;
  }
  return dev_get_private(d, guid, size, data);
}
int TRT_GUEST_ABI dxgi_get_parent(void* self, const void* riid, void** out) {  // 6
  if (!out) return kE_INVALIDARG;
  *out = nullptr;
  Device* d = dxgi_dev(self);
  void* hd = host_dxgi(d);
  if (!hd) {
    named_log("IDXGIDevice::GetParent (host has no IDXGIDevice)",
              "E_NOINTERFACE");
    return kE_NOINTERFACE;
  }
  int hr = kE_NOINTERFACE;
  if (void* f = host_slot(hd, 6)) {
    using fn = int (TRT_GUEST_ABI*)(void*, const void*, void**);
    hr = ((fn)f)(hd, riid, out);
  }
  host_release(hd);
  return hr;
}
int TRT_GUEST_ABI dxgi_get_adapter(void* self, void** out) {  // 7
  if (!out) return kE_INVALIDARG;
  *out = nullptr;
  Device* d = dxgi_dev(self);
  void* hd = host_dxgi(d);
  if (!hd) {
    named_log("IDXGIDevice::GetAdapter (host has no IDXGIDevice)",
              "E_NOINTERFACE");
    return kE_NOINTERFACE;
  }
  int hr = kE_NOINTERFACE;
  if (void* f = host_slot(hd, 7)) {
    using fn = int (TRT_GUEST_ABI*)(void*, void**);
    hr = ((fn)f)(hd, out);
  }
  host_release(hd);
  return hr;
}
int TRT_GUEST_ABI dxgi_create_surface(void* self, const void* desc, u32 num,  // 8
                                      u32 usage, const void* shared,
                                      void** out) {
  (void)self; (void)desc; (void)num; (void)usage; (void)shared;
  if (out) *out = nullptr;
  named_log("IDXGIDevice::CreateSurface", "E_NOTIMPL");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI dxgi_query_residency(void* self, void* const* resources,  // 9
                                       u32* residency, u32 num) {
  (void)self; (void)resources; (void)num;
  if (residency && num) memset(residency, 0, num * sizeof(u32));
  named_log("IDXGIDevice::QueryResourceResidency", "E_NOTIMPL");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI dxgi_set_gpu_priority(void* self, i32 prio) {  // 10
  (void)self; (void)prio;
  named_log("IDXGIDevice::SetGPUThreadPriority", "E_NOTIMPL (not faked)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI dxgi_get_gpu_priority(void* self, i32* prio) {  // 11
  (void)self;
  if (prio) *prio = 0;  // sane value for careless callers, still a failure
  named_log("IDXGIDevice::GetGPUThreadPriority", "E_NOTIMPL");
  return kE_NOTIMPL;
}
const void* const kVtblDxgi[] = {
    (const void*)&dxgi_qi, (const void*)&dxgi_addref,
    (const void*)&dxgi_release, (const void*)&dxgi_set_private,
    (const void*)&dxgi_set_private_iface, (const void*)&dxgi_get_private,
    (const void*)&dxgi_get_parent, (const void*)&dxgi_get_adapter,
    (const void*)&dxgi_create_surface, (const void*)&dxgi_query_residency,
    (const void*)&dxgi_set_gpu_priority, (const void*)&dxgi_get_gpu_priority};

int TRT_GUEST_ABI dev_qi(void* self, const void* riid, void** out) {
  if (!out) return kE_INVALIDARG;
  *out = nullptr;
  if (!riid) return kE_INVALIDARG;
  Device* d = as_dev(self);
  if (is_iunknown(riid) || guid_9b(riid, 0x0f) ||   // ID3D10Device
      guid_9b(riid, 0x8f)) {                        // ID3D10Device1
    dev_addref(d);
    *out = d;  // identity: one wrapper for Device/Device1/IUnknown
    return kS_OK;
  }
  if (guid_eq(riid, 0x54ec77fau, 0x1377, 0x44e6, 0x8c, 0x32, 0x88, 0xfd,
              0x5f, 0x44, 0xc8, 0x4c)) {  // IDXGIDevice
    dev_addref(d);
    *out = &d->dxgi;
    return kS_OK;
  }
  named_log("ID3D10Device::QueryInterface(unknown IID)", "E_NOINTERFACE");
  return kE_NOINTERFACE;
}

const void* const kVtblDevice[] = {
    (const void*)&dev_qi,                  // 0
    (const void*)&dev_addref_g,            // 1
    (const void*)&dev_release_g,           // 2
    (const void*)&dev_vs_set_cb,           // 3
    (const void*)&dev_ps_set_sr,           // 4
    (const void*)&dev_ps_set_shader,       // 5
    (const void*)&dev_ps_set_samplers,     // 6
    (const void*)&dev_vs_set_shader,       // 7
    (const void*)&dev_draw_indexed,        // 8
    (const void*)&dev_draw,                // 9
    (const void*)&dev_ps_set_cb,           // 10
    (const void*)&dev_ia_set_layout,       // 11
    (const void*)&dev_ia_set_vbs,          // 12
    (const void*)&dev_ia_set_ib,           // 13
    (const void*)&dev_draw_indexed_inst,   // 14
    (const void*)&dev_draw_inst,           // 15
    (const void*)&dev_gs_set_cb,           // 16
    (const void*)&dev_gs_set_shader,       // 17
    (const void*)&dev_ia_set_topo,         // 18
    (const void*)&dev_vs_set_sr,           // 19
    (const void*)&dev_vs_set_samplers,     // 20
    (const void*)&dev_set_predication,     // 21
    (const void*)&dev_gs_set_sr,           // 22
    (const void*)&dev_gs_set_samplers,     // 23
    (const void*)&dev_om_set_rts,          // 24
    (const void*)&dev_om_set_blend,        // 25
    (const void*)&dev_om_set_dss,          // 26
    (const void*)&dev_so_set_targets,      // 27
    (const void*)&dev_draw_auto,           // 28
    (const void*)&dev_rs_set_state,        // 29
    (const void*)&dev_rs_set_viewports,    // 30
    (const void*)&dev_rs_set_scissors,     // 31
    (const void*)&dev_copy_sub,            // 32
    (const void*)&dev_copy_res,            // 33
    (const void*)&dev_update_sub,          // 34
    (const void*)&dev_clear_rtv,           // 35
    (const void*)&dev_clear_dsv,           // 36
    (const void*)&dev_generate_mips,       // 37
    (const void*)&dev_resolve_sub,         // 38
    (const void*)&dev_vs_get_cb,           // 39
    (const void*)&dev_ps_get_sr,           // 40
    (const void*)&dev_ps_get_shader,       // 41
    (const void*)&dev_ps_get_samplers,     // 42
    (const void*)&dev_vs_get_shader,       // 43
    (const void*)&dev_ps_get_cb,           // 44
    (const void*)&dev_ia_get_layout,       // 45
    (const void*)&dev_ia_get_vbs,          // 46
    (const void*)&dev_ia_get_ib,           // 47
    (const void*)&dev_gs_get_cb,           // 48
    (const void*)&dev_gs_get_shader,       // 49
    (const void*)&dev_ia_get_topo,         // 50
    (const void*)&dev_vs_get_sr,           // 51
    (const void*)&dev_vs_get_samplers,     // 52
    (const void*)&dev_get_predication,     // 53
    (const void*)&dev_gs_get_sr,           // 54
    (const void*)&dev_gs_get_samplers,     // 55
    (const void*)&dev_om_get_rts,          // 56
    (const void*)&dev_om_get_blend,        // 57
    (const void*)&dev_om_get_dss,          // 58
    (const void*)&dev_so_get_targets,      // 59
    (const void*)&dev_rs_get_state,        // 60
    (const void*)&dev_rs_get_viewports,    // 61
    (const void*)&dev_rs_get_scissors,     // 62
    (const void*)&dev_get_removed_reason,  // 63
    (const void*)&dev_set_exception_mode,  // 64
    (const void*)&dev_get_exception_mode,  // 65
    (const void*)&dev_get_private,         // 66
    (const void*)&dev_set_private,         // 67
    (const void*)&dev_set_private_iface,   // 68
    (const void*)&dev_clear_state,         // 69
    (const void*)&dev_flush,               // 70
    (const void*)&dev_create_buffer,       // 71
    (const void*)&dev_create_tex1d,        // 72
    (const void*)&dev_create_tex2d,        // 73
    (const void*)&dev_create_tex3d,        // 74
    (const void*)&dev_create_srv,          // 75
    (const void*)&dev_create_rtv,          // 76
    (const void*)&dev_create_dsv,          // 77
    (const void*)&dev_create_layout,       // 78
    (const void*)&dev_create_vs,           // 79
    (const void*)&dev_create_gs,           // 80
    (const void*)&dev_create_gs_so,        // 81
    (const void*)&dev_create_ps,           // 82
    (const void*)&dev_create_blend,        // 83
    (const void*)&dev_create_dss,          // 84
    (const void*)&dev_create_raster,       // 85
    (const void*)&dev_create_sampler,      // 86
    (const void*)&dev_create_query,        // 87
    (const void*)&dev_create_predicate,    // 88
    (const void*)&dev_create_counter,      // 89
    (const void*)&dev_check_format,        // 90
    (const void*)&dev_check_msaa,          // 91
    (const void*)&dev_check_counter_info,  // 92
    (const void*)&dev_check_counter,       // 93
    (const void*)&dev_get_creation_flags,  // 94
    (const void*)&dev_open_shared,         // 95
    (const void*)&dev_set_text_filter,     // 96
    (const void*)&dev_get_text_filter,     // 97
    (const void*)&dev_create_srv1,         // 98  Device1
    (const void*)&dev_create_blend1,       // 99  Device1
    (const void*)&dev_get_feature_level,   // 100 Device1
};
static_assert(sizeof(kVtblDevice) / sizeof(kVtblDevice[0]) == 101,
              "ID3D10Device1 vtable must be 101 slots");

// ---- device creation ----
// D3D10_DRIVER_TYPE: HARDWARE=0 REFERENCE=1 NULL=2 SOFTWARE=3.
// Flags: SINGLETHREADED=0x1 DEBUG=0x2 SWITCH_TO_REF=0x4
// PREVENT_INTERNAL_THREADING_OPTIMIZATIONS=0x8 ALLOW_NULL_FROM_MAP=0x10
// (10.1 BGRA_SUPPORT=0x20).
bool level_known(u32 level) {
  return level == 0x9100 || level == 0x9200 || level == 0x9300 ||
         level == 0xa000 || level == 0xa100;
}

int create_device_common(u32 driver_type, u32 flags, u32 sdk_version,
                         u32 sdk_expected, bool has_level, u32 level_req,
                         Device** out_dev, const char* what) {
  *out_dev = nullptr;
  if (driver_type != 0) {
    if (driver_type <= 3) {
      named_log(what, "DXGI_ERROR_UNSUPPORTED (only HARDWARE maps to the host D3D11 device)");
      return kDXGI_UNSUPPORTED;
    }
    named_log(what, "E_INVALIDARG (unknown D3D10_DRIVER_TYPE)");
    return kE_INVALIDARG;
  }
  if (flags & 0x4u) {  // SWITCH_TO_REF
    named_log(what, "DXGI_ERROR_UNSUPPORTED (SWITCH_TO_REF: no reference device)");
    return kDXGI_UNSUPPORTED;
  }
  if (has_level && !level_known(level_req)) {
    named_log(what, "E_INVALIDARG (unknown D3D10_FEATURE_LEVEL1)");
    return kE_INVALIDARG;
  }
  const trt_gpu_hooks* hooks = trt_gpu_hooks_get();
  if (!hooks || !hooks->device || !hooks->context) {
    named_log(what, "DXGI_ERROR_UNSUPPORTED (no host D3D11 device/context)");
    return kDXGI_UNSUPPORTED;
  }
  // Feature-level honesty: never silently downgrade. Plain D3D10 needs
  // FL10_0; Device1 needs exactly the requested level or better host.
  u32 level = has_level ? level_req : 0xa000;
  if (hooks->feature_level < level) {
    char buf[160];
    snprintf(buf, sizeof(buf),
             "%s: guest needs FL 0x%x, host is 0x%x", what, level,
             hooks->feature_level);
    named_log(buf, "DXGI_ERROR_UNSUPPORTED");
    return kDXGI_UNSUPPORTED;
  }
  if (sdk_version != sdk_expected) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%s: unexpected SDK version %u (expected %u)",
             what, sdk_version, sdk_expected);
    named_log(buf, "accepted");
  }
  if (flags) {
    // Host device already exists; creation flags cannot be applied
    // retroactively (same convention as the D3D11 bridge). Stored and
    // returned verbatim by GetCreationFlags.
    char buf[128];
    snprintf(buf, sizeof(buf), "%s: creation flags 0x%x", what, flags);
    named_log(buf, "accepted, stored (host device pre-exists)");
  }
  Device* d = new Device{};
  d->vtbl = kVtblDevice;
  d->magic = kMagicDev;
  d->ref.store(1);
  d->host_dev = hooks->device;
  d->host_ctx = hooks->context;
  host_addref(d->host_dev);
  host_addref(d->host_ctx);
  d->flags = flags;
  d->level = level;
  d->dxgi.vtbl = kVtblDxgi;
  d->dxgi.dev = d;
  *out_dev = d;
  return kS_OK;
}

int create_and_swapchain_common(u32 driver_type, u32 flags, u32 sdk,
                                u32 sdk_expected, bool has_level,
                                u32 level_req, const void* sc_desc,
                                void** out_sc, void** out_dev,
                                const char* what) {
  if (out_sc) *out_sc = nullptr;
  if (out_dev) *out_dev = nullptr;
  Device* d = nullptr;
  int hr = create_device_common(driver_type, flags, sdk, sdk_expected,
                                has_level, level_req, &d, what);
  if (hr < 0) return hr;
  if (out_sc) {
    hr = trt_bridge_create_swapchain_from_desc(sc_desc, out_sc);
    if (hr < 0) {
      dev_release(d);
      *out_sc = nullptr;
      return hr;
    }
  }
  if (out_dev) *out_dev = d;
  else dev_release(d);
  return kS_OK;
}

} // namespace

extern "C" {

// D3D10CreateDevice(adapter, driver, flags, sdk, &device)
int TRT_GUEST_ABI trt_D3D10CreateDevice(void* adapter, u32 driver_type,
                                        u32 flags, u32 sdk_version,
                                        void** out_device) {
  (void)adapter;  // host device is the only adapter (D3D11 bridge parity)
  if (!out_device) return kE_INVALIDARG;
  *out_device = nullptr;
  Device* d = nullptr;
  int hr = create_device_common(driver_type, flags, sdk_version, 29, false,
                                0xa000, &d, "D3D10CreateDevice");
  if (hr >= 0) *out_device = d;
  return hr;
}
// Real signature has SIX args: (adapter, driver, flags, sdk, &device)
// is five... the SDK prototype is D3D10CreateDevice(IDXGIAdapter*,
// D3D10_DRIVER_TYPE, HMODULE, UINT, UINT, ID3D10Device**) — software
// module handle included. The registered export below is the 6-arg one.
int TRT_GUEST_ABI trt_D3D10CreateDevice6(void* adapter, u32 driver_type,
                                         void* software, u32 flags,
                                         u32 sdk_version, void** out_device) {
  (void)software;
  return trt_D3D10CreateDevice(adapter, driver_type, flags, sdk_version,
                               out_device);
}
// D3D10CreateDeviceAndSwapChain(adapter, driver, software, flags, sdk,
//                               sc_desc, &swapchain, &device) = 8 args.
int TRT_GUEST_ABI trt_D3D10CreateDeviceAndSwapChain(
    void* adapter, u32 driver_type, void* software, u32 flags,
    u32 sdk_version, const void* sc_desc, void** out_sc, void** out_dev) {
  (void)adapter; (void)software;
  return create_and_swapchain_common(driver_type, flags, sdk_version, 29,
                                     false, 0xa000, sc_desc, out_sc,
                                     out_dev,
                                     "D3D10CreateDeviceAndSwapChain");
}
// D3D10CreateDevice1(adapter, driver, software, flags, level, sdk,
//                    &device) = 7 args.
int TRT_GUEST_ABI trt_D3D10CreateDevice1(void* adapter, u32 driver_type,
                                         void* software, u32 flags,
                                         u32 level, u32 sdk_version,
                                         void** out_device) {
  (void)adapter; (void)software;
  if (!out_device) return kE_INVALIDARG;
  *out_device = nullptr;
  Device* d = nullptr;
  int hr = create_device_common(driver_type, flags, sdk_version, 32, true,
                                level, &d, "D3D10CreateDevice1");
  if (hr >= 0) *out_device = d;
  return hr;
}
// D3D10CreateDeviceAndSwapChain1(adapter, driver, software, flags, level,
//                                sdk, sc_desc, &swapchain, &device) = 9.
int TRT_GUEST_ABI trt_D3D10CreateDeviceAndSwapChain1(
    void* adapter, u32 driver_type, void* software, u32 flags, u32 level,
    u32 sdk_version, const void* sc_desc, void** out_sc, void** out_dev) {
  (void)adapter; (void)software;
  return create_and_swapchain_common(driver_type, flags, sdk_version, 32,
                                     true, level, sc_desc, out_sc, out_dev,
                                     "D3D10CreateDeviceAndSwapChain1");
}
// D3D10CoreCreateDevice(factory, adapter, flags, level, &device) = 5.
int TRT_GUEST_ABI trt_D3D10CoreCreateDevice(void* factory, void* adapter,
                                            u32 flags, u32 level_or_unknown,
                                            void** out_device) {
  (void)factory; (void)adapter;
  if (!out_device) return kE_INVALIDARG;
  *out_device = nullptr;
  Device* d = nullptr;
  bool has = level_known(level_or_unknown);
  int hr = create_device_common(0, flags, 29, 29, has,
                                has ? level_or_unknown : 0xa000, &d,
                                "D3D10CoreCreateDevice");
  if (hr >= 0) *out_device = d;
  return hr;
}
int TRT_GUEST_ABI trt_D3D10CoreRegisterLayers(void) {
  // No debug layers exist to register; registering nothing is what a
  // no-layer process does. Named so the log shows it was asked.
  named_log("D3D10CoreRegisterLayers", "S_OK (no layers exist)");
  return kS_OK;
}

// ---- ID3D10Blob ----
namespace {
struct Blob {
  const void* const* vtbl;
  u32 magic;
  std::atomic<u32> ref;
  size_t size;
  void* data;
};
int TRT_GUEST_ABI blob_qi(void* self, const void* riid, void** out) {
  if (!out) return kE_INVALIDARG;
  *out = nullptr;
  Blob* b = static_cast<Blob*>(self);
  if (is_iunknown(riid) ||
      guid_eq(riid, 0x8ba5fb08u, 0x5195, 0x40e2, 0xac, 0x58, 0x0d, 0x98,
              0x9c, 0x3a, 0x01, 0x02)) {  // ID3D10Blob
    b->ref.fetch_add(1);
    *out = b;
    return kS_OK;
  }
  named_log("ID3D10Blob::QueryInterface(unknown IID)", "E_NOINTERFACE");
  return kE_NOINTERFACE;
}
u32 TRT_GUEST_ABI blob_addref(void* self) {
  return static_cast<Blob*>(self)->ref.fetch_add(1) + 1;
}
u32 TRT_GUEST_ABI blob_release(void* self) {
  Blob* b = static_cast<Blob*>(self);
  u32 r = b->ref.fetch_sub(1) - 1;
  if (r == 0) {
    free(b->data);
    delete b;
  }
  return r;
}
void* TRT_GUEST_ABI blob_ptr(void* self) {
  return static_cast<Blob*>(self)->data;
}
size_t TRT_GUEST_ABI blob_size(void* self) {
  return static_cast<Blob*>(self)->size;
}
const void* const kVtblBlob[] = {(const void*)&blob_qi,
                                 (const void*)&blob_addref,
                                 (const void*)&blob_release,
                                 (const void*)&blob_ptr,
                                 (const void*)&blob_size};
} // namespace

int TRT_GUEST_ABI trt_D3D10CreateBlob(size_t size, void** out) {
  if (!out) return kE_INVALIDARG;
  *out = nullptr;
  Blob* b = new Blob{};
  b->vtbl = kVtblBlob;
  b->magic = kMagicBlob;
  b->ref.store(1);
  b->size = size;
  b->data = size ? calloc(1, size) : nullptr;
  if (size && !b->data) {
    delete b;
    return static_cast<int>(0x8007000eu);  // E_OUTOFMEMORY
  }
  *out = b;
  return kS_OK;
}

// ---- shader profile strings ----
const char* profile_for(void* device, const char* p40, const char* p41,
                        const char* what) {
  if (!device) {
    named_log(what, "null device; returning 4_0 profile (FL10 floor)");
    return p40;
  }
  const Device* d = static_cast<const Device*>(device);
  if (d->magic == kMagicDev && d->vtbl == kVtblDevice)
    return d->level >= 0xa100 ? p41 : p40;
  return p40;
}
const char* TRT_GUEST_ABI trt_D3D10GetVertexShaderProfile(void* device) {
  return profile_for(device, "vs_4_0", "vs_4_1",
                     "D3D10GetVertexShaderProfile");
}
const char* TRT_GUEST_ABI trt_D3D10GetGeometryShaderProfile(void* device) {
  return profile_for(device, "gs_4_0", "gs_4_1",
                     "D3D10GetGeometryShaderProfile");
}
const char* TRT_GUEST_ABI trt_D3D10GetPixelShaderProfile(void* device) {
  return profile_for(device, "ps_4_0", "ps_4_1",
                     "D3D10GetPixelShaderProfile");
}

// ---- shader compile family ----
// D3D10CompileShader forwards to the host D3DCompile hook when the
// host installed one (same route as bridge_d3dx9). The rest have no
// callable host route in this slice and named-fail; no compiler is
// invented here.
extern void* trt_d3dx_get_compiler(void);
int TRT_GUEST_ABI trt_D3D10CompileShader(const void* src, size_t len,
                                         const char* filename,
                                         const void* defines,
                                         const void* include,
                                         const char* entry,
                                         const char* profile, u32 flags,
                                         void** out_shader,
                                         void** out_errors) {
  if (out_shader) *out_shader = nullptr;
  if (out_errors) *out_errors = nullptr;
  using compile_fn = int (TRT_GUEST_ABI*)(const void*, size_t, const char*,
                                          const void*, const void*,
                                          const char*, const char*, u32, u32,
                                          void**, void**);
  compile_fn compile = (compile_fn)trt_d3dx_get_compiler();
  if (!compile) {
    named_log("D3D10CompileShader", "E_NOTIMPL (no host compiler hook installed)");
    return kE_NOTIMPL;
  }
  return compile(src, len, filename, defines, include, entry, profile,
                 flags, 0, out_shader, out_errors);
}
int TRT_GUEST_ABI trt_D3D10PreprocessShader(const void* src, size_t len,
                                            const char* filename,
                                            const void* defines,
                                            const void* include,
                                            void** out_text,
                                            void** out_errors) {
  (void)src; (void)len; (void)filename; (void)defines; (void)include;
  if (out_text) *out_text = nullptr;
  if (out_errors) *out_errors = nullptr;
  named_log("D3D10PreprocessShader", "E_NOTIMPL (no host preprocess route)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10DisassembleShader(const void* bytecode, size_t len,
                                             u32 flags, const char* comments,
                                             void** out_text) {
  (void)bytecode; (void)len; (void)flags; (void)comments;
  if (out_text) *out_text = nullptr;
  named_log("D3D10DisassembleShader", "E_NOTIMPL (no host disassemble route)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10ReflectShader(const void* bytecode, size_t len,
                                         void** out_reflection) {
  (void)bytecode; (void)len;
  if (out_reflection) *out_reflection = nullptr;
  named_log("D3D10ReflectShader",
            "E_NOTIMPL (ID3D10ShaderReflection not wrapped in slice 1)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10GetInputSignatureBlob(const void* bytecode,
                                                 size_t len, void** out) {
  (void)bytecode; (void)len;
  if (out) *out = nullptr;
  named_log("D3D10GetInputSignatureBlob", "E_NOTIMPL (no host route)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10GetOutputSignatureBlob(const void* bytecode,
                                                  size_t len, void** out) {
  (void)bytecode; (void)len;
  if (out) *out = nullptr;
  named_log("D3D10GetOutputSignatureBlob", "E_NOTIMPL (no host route)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10GetShaderDebugInfo(const void* bytecode,
                                              size_t len, void** out) {
  (void)bytecode; (void)len;
  if (out) *out = nullptr;
  named_log("D3D10GetShaderDebugInfo", "E_NOTIMPL");
  return kE_NOTIMPL;
}

// ---- effects + state blocks: parked, named-fail ----
int TRT_GUEST_ABI trt_D3D10CompileEffectFromMemory(
    const void* src, size_t len, const char* filename, const void* defines,
    const void* include, u32 hlsl_flags, u32 fx_flags, void* device,
    void** out_effect, void** out_errors) {
  (void)src; (void)len; (void)filename; (void)defines; (void)include;
  (void)hlsl_flags; (void)fx_flags; (void)device;
  if (out_effect) *out_effect = nullptr;
  if (out_errors) *out_errors = nullptr;
  named_log("D3D10CompileEffectFromMemory",
            "E_NOTIMPL (binary effect runtime absent)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10CreateEffectFromMemory(const void* data,
                                                  size_t len, u32 flags,
                                                  void* device,
                                                  void* pool,
                                                  void** out_effect) {
  (void)data; (void)len; (void)flags; (void)device; (void)pool;
  if (out_effect) *out_effect = nullptr;
  named_log("D3D10CreateEffectFromMemory",
            "E_NOTIMPL (binary effect runtime absent)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10CreateEffectPoolFromMemory(const void* data,
                                                      size_t len, u32 flags,
                                                      void* device,
                                                      void** out_pool) {
  (void)data; (void)len; (void)flags; (void)device;
  if (out_pool) *out_pool = nullptr;
  named_log("D3D10CreateEffectPoolFromMemory",
            "E_NOTIMPL (binary effect runtime absent)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10CreateStateBlock(void* device, const void* mask,
                                            void** out_block) {
  (void)device; (void)mask;
  if (out_block) *out_block = nullptr;
  named_log("D3D10CreateStateBlock",
            "E_NOTIMPL (state-block capture parked past slice 1)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10StateBlockMaskUnion(const void* a, const void* b,
                                               void* out) {
  (void)a; (void)b; (void)out;
  named_log("D3D10StateBlockMaskUnion",
            "E_NOTIMPL (mask layout unverifiable locally; not guessed)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10StateBlockMaskDifference(const void* a,
                                                    const void* b,
                                                    void* out) {
  (void)a; (void)b; (void)out;
  named_log("D3D10StateBlockMaskDifference",
            "E_NOTIMPL (mask layout unverifiable locally; not guessed)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10StateBlockMaskEnableCapture(void* mask, u32 type,
                                                       u32 start, u32 count) {
  (void)mask; (void)type; (void)start; (void)count;
  named_log("D3D10StateBlockMaskEnableCapture", "E_NOTIMPL (mask layout unverifiable locally)");
  return kE_NOTIMPL;
}
int TRT_GUEST_ABI trt_D3D10StateBlockMaskDisableCapture(void* mask, u32 type,
                                                        u32 start, u32 count) {
  (void)mask; (void)type; (void)start; (void)count;
  named_log("D3D10StateBlockMaskDisableCapture", "E_NOTIMPL (mask layout unverifiable locally)");
  return kE_NOTIMPL;
}
i32 TRT_GUEST_ABI trt_D3D10StateBlockMaskGetSetting(const void* mask,
                                                    u32 type, u32 entry) {
  (void)mask; (void)type; (void)entry;
  named_log("D3D10StateBlockMaskGetSetting", "FALSE (mask layout unverifiable locally)");
  return 0;
}

// ---- registration ----
const trt_named_fn k_d3d10_fns[] = {
    {"D3D10CreateDevice", (void*)&trt_D3D10CreateDevice6},
    {"D3D10CreateDeviceAndSwapChain",
     (void*)&trt_D3D10CreateDeviceAndSwapChain},
    {"D3D10CreateBlob", (void*)&trt_D3D10CreateBlob},
    {"D3D10CreateStateBlock", (void*)&trt_D3D10CreateStateBlock,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10StateBlockMaskUnion", (void*)&trt_D3D10StateBlockMaskUnion,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10StateBlockMaskDifference",
     (void*)&trt_D3D10StateBlockMaskDifference, TRT_IMPL_NAMED_SILENT},
    {"D3D10StateBlockMaskEnableCapture",
     (void*)&trt_D3D10StateBlockMaskEnableCapture, TRT_IMPL_NAMED_SILENT},
    {"D3D10StateBlockMaskDisableCapture",
     (void*)&trt_D3D10StateBlockMaskDisableCapture, TRT_IMPL_NAMED_SILENT},
    {"D3D10StateBlockMaskGetSetting",
     (void*)&trt_D3D10StateBlockMaskGetSetting, TRT_IMPL_NAMED_SILENT},
    {"D3D10CompileShader", (void*)&trt_D3D10CompileShader},
    {"D3D10PreprocessShader", (void*)&trt_D3D10PreprocessShader,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10DisassembleShader", (void*)&trt_D3D10DisassembleShader,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10ReflectShader", (void*)&trt_D3D10ReflectShader,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10GetVertexShaderProfile", (void*)&trt_D3D10GetVertexShaderProfile},
    {"D3D10GetGeometryShaderProfile",
     (void*)&trt_D3D10GetGeometryShaderProfile},
    {"D3D10GetPixelShaderProfile", (void*)&trt_D3D10GetPixelShaderProfile},
    {"D3D10GetInputSignatureBlob", (void*)&trt_D3D10GetInputSignatureBlob,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10GetOutputSignatureBlob", (void*)&trt_D3D10GetOutputSignatureBlob,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10GetShaderDebugInfo", (void*)&trt_D3D10GetShaderDebugInfo,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10CompileEffectFromMemory", (void*)&trt_D3D10CompileEffectFromMemory,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10CreateEffectFromMemory", (void*)&trt_D3D10CreateEffectFromMemory,
     TRT_IMPL_NAMED_SILENT},
    {"D3D10CreateEffectPoolFromMemory",
     (void*)&trt_D3D10CreateEffectPoolFromMemory, TRT_IMPL_NAMED_SILENT},
};
const trt_named_fn k_d3d10_1_fns[] = {
    {"D3D10CreateDevice1", (void*)&trt_D3D10CreateDevice1},
    {"D3D10CreateDeviceAndSwapChain1",
     (void*)&trt_D3D10CreateDeviceAndSwapChain1},
    // Wine's d3d10_1.spec also lists these two; same implementation.
    {"D3D10CreateBlob", (void*)&trt_D3D10CreateBlob},
    {"D3D10CompileShader", (void*)&trt_D3D10CompileShader},
};
const trt_named_fn k_d3d10core_fns[] = {
    {"D3D10CoreCreateDevice", (void*)&trt_D3D10CoreCreateDevice},
    {"D3D10CoreRegisterLayers", (void*)&trt_D3D10CoreRegisterLayers},
};

int trt_bridge_register_d3d10(void) {
  trt_module_register("d3d10.dll", TRT_ROUTE_BUILTIN, k_d3d10_fns,
                      (int)(sizeof(k_d3d10_fns) / sizeof(k_d3d10_fns[0])));
  trt_module_register("d3d10_1.dll", TRT_ROUTE_BUILTIN, k_d3d10_1_fns,
                      (int)(sizeof(k_d3d10_1_fns) /
                            sizeof(k_d3d10_1_fns[0])));
  trt_module_register("d3d10core.dll", TRT_ROUTE_BUILTIN, k_d3d10core_fns,
                      (int)(sizeof(k_d3d10core_fns) /
                            sizeof(k_d3d10core_fns[0])));
  return 0;
}

} // extern "C"
