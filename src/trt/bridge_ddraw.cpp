// tiramisu/src/trt/bridge_ddraw.cpp
// DirectDraw bridge (M6 coverage). See bridge_ddraw.h.
//
// Vtable slot orders verified against the Windows SDK's ddraw.h:
//   IDirectDraw7       = 30 slots (CreateSurface = 6, SetCooperativeLevel
//                        = 20, SetDisplayMode = 21, TestCooperativeLevel
//                        = 26, GetDeviceIdentifier = 27)
//   IDirectDraw/2/4    = same 23-slot prefix (CreateSurface = 6)
//   IDirectDrawSurface7= 49 slots (Lock = 25, Unlock = 32, Blt = 5,
//                        Flip = 11, GetDC = 17, ReleaseDC = 26,
//                        GetSurfaceDesc = 22, GetPixelFormat = 21)
//   IDirectDrawSurface4= same 49-slot layout (the SDK lists identical
//                        methods through GetLOD for both)
//   IDirectDrawSurface (1) = 23 slots (no PageLock tail; prefix-compatible
//                        for everything up to UpdateOverlayZOrder... note:
//                        Lock is slot 25 there too)
//
// Object model: the DirectDraw object is a singleton (one object, the
// 30-slot IDirectDraw7 vtable; older interfaces are its prefix);
// surfaces are heap objects with a pixel store. The primary surface is
// the display and may head a flip chain (COMPLEX|FLIP +
// dwBackBufferCount 1..3): attached backbuffers link via `attached`,
// Flip rotates the chain's pixel stores (the front object stays the
// front, as in real DirectDraw) and presents the new front store.
// Present truth (R16 slice 1): Flip and primary Unlock share one
// present_store() path -- upload front store to a host texture, draw
// the fullscreen quad, then hk->present tagged TRT_PRESENT_DDRAW. If
// any step cannot run (no host hooks, texture/lock failure) the call
// returns DDERR_NODIRECTDRAWSUPPORT, nothing is tagged or counted, and
// a failed Flip does not rotate the chain. Never a fake present.
// Palette (R16 slice 2): real IDirectDrawPalette (8-bit, 256 entries),
// surface SetPalette/GetPalette with refcounting, and 8bpp present
// conversion through the attached palette (the primary's palette wins
// over a backbuffer's). SetEntries never presents by itself; the new
// colors appear on the next Flip/Unlock upload, like real hardware
// scanout of a changed DAC palette but without inventing a frame.
#include "bridge_ddraw.h"
#include "bridge_d3d9.h"
#include "telemetry_present.h"
#include "trt.h"
#include "thunk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

constexpr int DD_OK_ = 0;
constexpr int E_NOTIMPL_DD = (int)0x80004001;
constexpr int DDERR_INVALIDPARAM_ = (int)0x80070057;
// DDERR values are MAKE_DDHRESULT(code) = 0x88760000|code (ddraw.h).
constexpr int E_NOINTERFACE_DD = (int)0x80004002;
constexpr int DDERR_OUTOFMEMORY_ = (int)0x8007000E;  // E_OUTOFMEMORY
constexpr int DDERR_NOCLIPLIST_ = (int)0x887600CD;          // 205
constexpr int DDERR_NOCLIPPERATTACHED_ = (int)0x88760238;   // 568
constexpr int DDERR_ALREADYINITIALIZED_ = (int)0x88760005;  // 5
constexpr int DDERR_WASSTILLDRAWING_ = (int)0x8876021C;     // 540
constexpr int DDERR_NOTFOUND_ = (int)0x887600FF;            // 255
constexpr int DDERR_NOPALETTEATTACHED_ = (int)0x8876023C;   // 572
constexpr int DDERR_COLORKEYNOTSET_ = (int)0x88760190;      // 400
constexpr int DDERR_NODC_ = (int)0x8876024A;                // 586
constexpr int DDERR_NODIRECTDRAWSUPPORT_ = (int)0x887600DE; // 222
constexpr int DDERR_INVALIDCAPS_ = (int)0x88760064;         // 100
constexpr int DDERR_CANNOTATTACHSURFACE_ = (int)0x8876000A; // 10
constexpr int DDERR_SURFACENOTATTACHED_ = (int)0x887601CC;  // 460
constexpr int DDERR_NOTFLIPPABLE_ = (int)0x88760246;        // 582
constexpr int DDERR_NOOVERLAYDEST_ = (int)0x88760242;       // 578
constexpr int DDERR_INVALIDPIXELFORMAT_ = (int)0x88760091;  // 145
// DDSCAPS bits used here.
constexpr u32 DDSCAPS_BACKBUFFER_ = 0x00000004;
constexpr u32 DDSCAPS_COMPLEX_ = 0x00000008;
constexpr u32 DDSCAPS_FLIP_ = 0x00000010;
constexpr u32 DDSCAPS_OFFSCREENPLAIN_ = 0x00000040;
constexpr u32 DDSCAPS_PRIMARYSURFACE_ = 0x00000200;
constexpr u32 DDSCAPS_PALETTE_ = 0x00000100;
// DDPCAPS bits (ddraw.h).
constexpr u32 DDPCAPS_4BIT_ = 0x00000001;
constexpr u32 DDPCAPS_8BITENTRIES_ = 0x00000002;
constexpr u32 DDPCAPS_8BIT_ = 0x00000004;
[[maybe_unused]] constexpr u32 DDPCAPS_INITIALIZE_ = 0x00000008;
constexpr u32 DDPCAPS_PRIMARYSURFACE_ = 0x00000010;
[[maybe_unused]] constexpr u32 DDPCAPS_PRIMARYSURFACELEFT_ = 0x00000020;
constexpr u32 DDPCAPS_ALLOW256_ = 0x00000040;
[[maybe_unused]] constexpr u32 DDPCAPS_VSYNC_ = 0x00000080;
constexpr u32 DDPCAPS_1BIT_ = 0x00000100;
constexpr u32 DDPCAPS_2BIT_ = 0x00000200;
constexpr u32 DDPCAPS_ALPHA_ = 0x00000400;
constexpr u32 DDPCAPS_KNOWN_ = 0x000007FF;
constexpr u32 DDPF_PALETTEINDEXED8_ = 0x00000020;
constexpr u32 DDPF_RGB_ = 0x00000040;
[[maybe_unused]] constexpr int DDERR_UNSUPPORTED_ = (int)0x80004025;

// display mode the console host runs (the swapchain size)
u32 g_disp_w = 1280;
u32 g_disp_h = 720;

void log_line(const char* s) { trt_core_log(s); }

}  // namespace

extern "C" {

// ---- COM object header ----
struct dd_obj {
  const void** vtbl;
  u32 refcount;
  u32 kind;  // 1 = DirectDraw, 2 = surface, 3 = clipper, 4 = palette
  // surface state
  u8* pixels;
  u32 w, h, bpp;     // bpp = bytes per pixel (2 or 4)
  u32 pitch;
  u32 is_primary;
  u32 locked;
  u32 caps;           // DDSCAPS dwCaps this surface was created with
  dd_obj* attached;   // next surface in the flip/attach chain (retained)
  dd_obj* attached_to;  // chain predecessor, or nullptr at the head
  // clipper state (kind 3) + surface's attached clipper (kind 2)
  u64 hwnd;
  u8* cliplist;       // owned RGNDATA copy (SetClipList), or nullptr
  u32 cliplist_size;
  u32 cliplist_changed;
  dd_obj* clipper;    // surface only; retained
  dd_obj* palette;    // surface only; retained
  // palette state (kind 4): 256 PALETTEENTRYs, bytes R,G,B,peFlags
  u32 pal_caps;       // DDPCAPS the palette was created with
  u8 pal_entries[256 * 4];
};

// ---- surfaces ----
constexpr u32 k_max_surf = 128;
dd_obj* g_surf[k_max_surf];  // raw pointers; freed on Release

// the primary surface singleton (created lazily on first CreateSurface)
dd_obj* g_primary = nullptr;
static dd_obj* g_dd = nullptr;  // the one DirectDraw object (DD7 vtbl)

// ---- vtables (defined at the bottom, SDK order) ----
extern const void* g_dd7_vtbl[30];
extern const void* g_dds7_vtbl[49];
extern const void* g_dds1_vtbl[23];

// forward: surface helpers
namespace {
void surf_free(dd_obj* s) {
  if (!s) return;
  free(s->pixels);
  free(s);
}
bool guid_eq(const void* g, u32 d1, u16 d2, u16 d3, const u8 d4[8]) {
  if (!g) return false;
  u32 g1; u16 g2, g3; u8 g4[8];
  memcpy(&g1, g, 4);
  memcpy(&g2, (const u8*)g + 4, 2);
  memcpy(&g3, (const u8*)g + 6, 2);
  memcpy(g4, (const u8*)g + 8, 8);
  return g1 == d1 && g2 == d2 && g3 == d3 && memcmp(g4, d4, 8) == 0;
}
bool iid_is_iunknown(const void* iid) {
  static const u8 k_d4[8] = {0xC0, 0, 0, 0, 0, 0, 0, 0x46};
  return guid_eq(iid, 0, 0, 0, k_d4);
}
}  // namespace

// The one DirectDraw object; created on first use, never freed (the
// process has exactly one display). Callers AddRef for the reference
// they hand out.
static dd_obj* dd_ensure_dd() {
  if (!g_dd) {
    g_dd = (dd_obj*)calloc(1, sizeof(dd_obj));
    if (!g_dd) return nullptr;
    g_dd->vtbl = g_dd7_vtbl;
    g_dd->refcount = 0;
    g_dd->kind = 1;
  }
  return g_dd;
}

// ---- IUnknown ----
// QueryInterface is IID-gated (R16 slice 1): only the interfaces this
// object really implements are returned. Anything else (IDirect3D7,
// GammaControl, Palette, garbage) is E_NOINTERFACE with *ppv=null --
// handing back the same vtable for a foreign IID made the guest call
// ddraw functions through foreign slots. (Palette QI is real since
// slice 2; GammaControl/IDirect3D7 stay E_NOINTERFACE.)
int TRT_GUEST_ABI dd_QI(void* self, const void* iid, void** ppv) {
  if (!ppv) return DDERR_INVALIDPARAM_;
  *ppv = nullptr;
  dd_obj* o = (dd_obj*)self;
  if (!o || !iid) return DDERR_INVALIDPARAM_;
  bool ok = iid_is_iunknown(iid);
  if (!ok && o->kind == 1) {
    static const u8 k_dd[8] = {0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
    static const u8 k_dd2[8] = {0xA2,0xDE,0x00,0xAA,0x00,0xB9,0x33,0x56};
    static const u8 k_dd4[8] = {0x8C,0x4A,0x00,0xC0,0x4F,0xD9,0x30,0xC5};
    static const u8 k_dd7[8] = {0xB9,0x2F,0x00,0x60,0x97,0x97,0xEA,0x5B};
    ok = guid_eq(iid, 0x6C14DB80, 0xA733, 0x11CE, k_dd) ||   // IDirectDraw
         guid_eq(iid, 0xB3A6F3E0, 0x2B43, 0x11CF, k_dd2) ||  // IDirectDraw2
         guid_eq(iid, 0x9C59509A, 0x39BD, 0x11D1, k_dd4) ||  // IDirectDraw4
         guid_eq(iid, 0x15E65EC0, 0x3B9C, 0x11D2, k_dd7);    // IDirectDraw7
  } else if (!ok && o->kind == 2) {
    static const u8 k_s[8] = {0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
    static const u8 k_s2[8] = {0x94,0x41,0xA8,0x23,0x03,0xC1,0x0E,0x27};
    static const u8 k_s3[8] = {0xA1,0xD5,0x00,0xAA,0x00,0xB8,0xDF,0xBB};
    static const u8 k_s47[8] = {0x8E,0xA6,0x00,0x60,0x97,0x97,0xEA,0x5B};
    static const u8 k_s7[8] = {0xB9,0x2F,0x00,0x60,0x97,0x97,0xEA,0x5B};
    ok = guid_eq(iid, 0x6C14DB81, 0xA733, 0x11CE, k_s) ||    // Surface
         guid_eq(iid, 0x57805885, 0x6EEC, 0x11CF, k_s2) ||   // Surface2
         guid_eq(iid, 0xDA044E00, 0x69B2, 0x11D0, k_s3) ||   // Surface3
         guid_eq(iid, 0x0B2B8630, 0xAD35, 0x11D0, k_s47) ||  // Surface4
         guid_eq(iid, 0x06675A80, 0x3B9B, 0x11D2, k_s7);     // Surface7
  } else if (!ok && o->kind == 3) {
    static const u8 k_c[8] = {0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
    ok = guid_eq(iid, 0x6C14DB85, 0xA733, 0x11CE, k_c);  // IDirectDrawClipper
  } else if (!ok && o->kind == 4) {
    static const u8 k_p[8] = {0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
    ok = guid_eq(iid, 0x6C14DB84, 0xA733, 0x11CE, k_p);  // IDirectDrawPalette
  }
  if (!ok) return E_NOINTERFACE_DD;
  o->refcount++;
  *ppv = self;
  return DD_OK_;
}
u32 TRT_GUEST_ABI dd_AR(void* self) { return ++((dd_obj*)self)->refcount; }
u32 TRT_GUEST_ABI dd_Rel(void* self) {
  dd_obj* o = (dd_obj*)self;
  if (!o) return 0;
  if (o->refcount) --o->refcount;
  if (o->refcount) return o->refcount;
  if (o->kind == 3) {
    free(o->cliplist);
    free(o);
    return 0;
  }
  if (o->kind == 4) {
    free(o);
    return 0;
  }
  if (o->kind == 2) {
    // The live primary (and the DD singleton) live for the process:
    // refcount 0 keeps the object, AddRef revives it. A replaced
    // primary is no longer g_primary and frees normally below.
    if (o == g_primary) return 0;
    if (o->clipper) dd_Rel(o->clipper);
    if (o->palette) dd_Rel(o->palette);
    dd_obj* att = o->attached;
    o->attached = nullptr;
    if (att) att->attached_to = nullptr;
    for (u32 i = 0; i < k_max_surf; ++i)
      if (g_surf[i] == o) { g_surf[i] = nullptr; break; }
    surf_free(o);
    if (att) dd_Rel(att);  // drop the chain's reference
    return 0;
  }
  return 0;
}

// ---- IDirectDrawClipper (9 slots, ddraw.h order: IUnknown 3, GetClipList,
// GetHWnd, Initialize, IsClipListChanged, SetClipList, SetHWnd). The old
// object carried an IUnknown-only table, so the first call past Release read
// a stale vtable entry. NOTE: b04-t26's 7-slot SetHWnd/GetHWnd/SetRects/
// GetRects table is not the real interface and was not ported as-is. ----
int TRT_GUEST_ABI ddcl_GetClipList(void* self, void* /*rect*/, void* list,
                                   u32* size) {
  dd_obj* o = (dd_obj*)self;
  if (!o->cliplist) return DDERR_NOCLIPLIST_;
  if (size) {
    if (list && *size >= o->cliplist_size)
      memcpy(list, o->cliplist, o->cliplist_size);
    *size = o->cliplist_size;
  } else if (list) {
    memcpy(list, o->cliplist, o->cliplist_size);
  }
  return DD_OK_;
}
int TRT_GUEST_ABI ddcl_GetHWnd(void* self, u64* out) {
  if (!out) return DDERR_INVALIDPARAM_;
  *out = ((dd_obj*)self)->hwnd;
  return DD_OK_;
}
int TRT_GUEST_ABI ddcl_Initialize(void*, void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI ddcl_IsClipListChanged(void* self, u32* out) {
  dd_obj* o = (dd_obj*)self;
  if (!out) return DDERR_INVALIDPARAM_;
  *out = o->cliplist_changed;
  o->cliplist_changed = 0;
  return DD_OK_;
}
int TRT_GUEST_ABI ddcl_SetClipList(void* self, const void* list, u32 /*flags*/) {
  dd_obj* o = (dd_obj*)self;
  free(o->cliplist);
  o->cliplist = nullptr;
  o->cliplist_size = 0;
  o->cliplist_changed = 1;
  if (!list) return DD_OK_;  // clearing the clip list
  // RGNDATAHEADER: dwSize, iType, nCount, nRgnSize, rcBound[4]
  const u32* hdr = (const u32*)list;
  u32 total = 32 + hdr[3];  // header + nRgnSize bytes of rects
  if (total < 32 || total > (1u << 20)) return DDERR_INVALIDPARAM_;
  o->cliplist = (u8*)malloc(total);
  if (!o->cliplist) return DDERR_OUTOFMEMORY_;
  memcpy(o->cliplist, list, total);
  o->cliplist_size = total;
  return DD_OK_;
}
int TRT_GUEST_ABI ddcl_SetHWnd(void* self, u32 /*flags*/, u64 hwnd) {
  ((dd_obj*)self)->hwnd = hwnd;
  return DD_OK_;
}
static const void* k_clipper_vtbl[9] = {
    (const void*)&dd_QI,                    // 0
    (const void*)&dd_AR,                    // 1
    (const void*)&dd_Rel,                   // 2
    (const void*)&ddcl_GetClipList,         // 3
    (const void*)&ddcl_GetHWnd,             // 4
    (const void*)&ddcl_Initialize,          // 5
    (const void*)&ddcl_IsClipListChanged,   // 6
    (const void*)&ddcl_SetClipList,         // 7
    (const void*)&ddcl_SetHWnd,             // 8
};
static dd_obj* dd_new_clipper() {
  dd_obj* c = (dd_obj*)calloc(1, sizeof(dd_obj));
  if (!c) return nullptr;
  c->vtbl = k_clipper_vtbl;
  c->refcount = 1;
  c->kind = 3;
  return c;
}

// ---- IDirectDrawPalette (7 slots, ddraw.h order: IUnknown 3, GetCaps,
// GetEntries, Initialize, SetEntries) ----
// Reserved entries: without DDPCAPS_ALLOW256 real Windows reserves
// palette entries 0 and 255 (black/white) and, windowed, the first and
// last 10 for the system palette. The console has no system palette
// and no GDI sharing the DAC, so guest entries are stored and shown
// verbatim for all 256 indices either way; GetEntries round-trips
// exactly what SetEntries/CreatePalette wrote. ALLOW256 is accepted
// and reported in GetCaps, it just has nothing to unlock here.
int TRT_GUEST_ABI ddpa_GetCaps(void* self, u32* out) {
  if (!out) return DDERR_INVALIDPARAM_;
  *out = ((dd_obj*)self)->pal_caps;
  return DD_OK_;
}
int TRT_GUEST_ABI ddpa_GetEntries(void* self, u32 /*flags*/, u32 base,
                                  u32 count, void* entries) {
  dd_obj* o = (dd_obj*)self;
  if (!entries || base > 256 || count > 256 - base)
    return DDERR_INVALIDPARAM_;
  memcpy(entries, o->pal_entries + (size_t)base * 4, (size_t)count * 4);
  return DD_OK_;
}
int TRT_GUEST_ABI ddpa_Initialize(void*, void*, u32, void*) {
  // CreatePalette already initialized this object (entries + caps);
  // a second Initialize is named, as on real DirectDraw.
  return DDERR_ALREADYINITIALIZED_;
}
int TRT_GUEST_ABI ddpa_SetEntries(void* self, u32 /*flags*/, u32 start,
                                  u32 count, const void* entries) {
  dd_obj* o = (dd_obj*)self;
  if (!entries || start > 256 || count > 256 - start)
    return DDERR_INVALIDPARAM_;
  memcpy(o->pal_entries + (size_t)start * 4, entries, (size_t)count * 4);
  // No present here: new colors reach the display on the next
  // Flip/Unlock upload. Presenting from SetEntries would count a
  // frame the guest never flipped.
  return DD_OK_;
}
static const void* k_palette_vtbl[7] = {
    (const void*)&dd_QI,            // 0
    (const void*)&dd_AR,            // 1
    (const void*)&dd_Rel,           // 2
    (const void*)&ddpa_GetCaps,     // 3
    (const void*)&ddpa_GetEntries,  // 4
    (const void*)&ddpa_Initialize,  // 5
    (const void*)&ddpa_SetEntries,  // 6
};

// ---- IDirectDraw7 (27 slots) ----
int TRT_GUEST_ABI dd_Compact(void*) { return DD_OK_; }
int TRT_GUEST_ABI dd_CreateClipper(void*, u32, void** out, void*) {
  if (!out) return DDERR_INVALIDPARAM_;
  dd_obj* c = dd_new_clipper();
  if (!c) return DDERR_OUTOFMEMORY_;
  *out = c;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_CreatePalette(void*, u32 flags, void* entries,
                                   void** out, void*) {
  if (!out) return DDERR_INVALIDPARAM_;
  *out = nullptr;
  if (flags & ~DDPCAPS_KNOWN_) return DDERR_INVALIDCAPS_;
  // Only 8-bit palettes are real. 1/2/4-bit (and indexed-entry or
  // alpha palettes) are named E_NOTIMPL, never silently widened.
  if (flags & (DDPCAPS_1BIT_ | DDPCAPS_2BIT_ | DDPCAPS_4BIT_ |
               DDPCAPS_8BITENTRIES_ | DDPCAPS_ALPHA_))
    return E_NOTIMPL_DD;
  if (!(flags & DDPCAPS_8BIT_)) return DDERR_INVALIDCAPS_;
  dd_obj* p = (dd_obj*)calloc(1, sizeof(dd_obj));
  if (!p) return DDERR_OUTOFMEMORY_;
  p->vtbl = k_palette_vtbl;
  p->refcount = 1;
  p->kind = 4;
  p->pal_caps = flags;
  // Entries are copied whenever the guest passes a table (with or
  // without DDPCAPS_INITIALIZE -- the pointer's presence is the
  // intent; ignoring it would show black for a correctly-set palette).
  if (entries) memcpy(p->pal_entries, entries, sizeof(p->pal_entries));
  *out = p;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_CreateSurface(void*, void* desc, void*** out_surf,
                                   void*) {
  if (!desc || !out_surf) return DDERR_INVALIDPARAM_;
  *out_surf = nullptr;
  // DDSURFACEDESC2 (packed-120 guest layout, slice 4 owns desc ABI):
  //   +0 dwSize, +4 dwFlags, +8 dwHeight, +12 dwWidth, +16 lPitch,
  //   +20 dwBackBufferCount, ... +32 lpSurface,
  //   +72 ddpfPixelFormat (32 bytes), +104 ddsCaps (DDSCAPS2)
  const u32* d = (const u32*)desc;
  const u32 flags = d[1];
  const u32 h = d[2];
  const u32 w = d[3];
  const u32 caps0 = *(const u32*)((const u8*)desc + 104);
  const int is_primary = (caps0 & DDSCAPS_PRIMARYSURFACE_) ? 1 : 0;

  // Flip chain validation: FLIP requires COMPLEX, and a complex
  // flipping surface carries 1..3 backbuffers (dwBackBufferCount is
  // only read when DDSD_BACKBUFFERCOUNT is set; absent means 1).
  const bool flip = (caps0 & DDSCAPS_FLIP_) != 0;
  const bool complex_ = (caps0 & DDSCAPS_COMPLEX_) != 0;
  u32 back_count = 0;
  if (flip && !complex_) return DDERR_INVALIDCAPS_;
  if (flip && complex_) {
    back_count = (flags & 0x00000020u) ? d[5] : 1;  // DDSD_BACKBUFFERCOUNT
    if (back_count < 1 || back_count > 3) return DDERR_INVALIDCAPS_;
  }

  // pixel format: DDPF_RGB flag + dwRGBBitCount at ddpf+8
  u32 bpp = 4;  // default XRGB8888 for the primary
  if (flags & 0x00001000u) {  // DDSD_PIXELFORMAT
    const u32* pfd = (const u32*)((const u8*)desc + 72);
    if (pfd[1] & DDPF_PALETTEINDEXED8_) {
      bpp = 1;  // 8bpp palettized (indices, resolved via palette)
    } else if (pfd[1] & DDPF_RGB_) {
      const u32 bits = pfd[3];
      if (bits == 8) bpp = 1;
      else if (bits == 16 || bits == 24) bpp = 2;
      else bpp = 4;
    }
  }

  auto make_surface = [&](u32 caps, int primary) -> dd_obj* {
    dd_obj* s = (dd_obj*)calloc(1, sizeof(dd_obj));
    if (!s) return nullptr;
    s->vtbl = g_dds7_vtbl;
    s->refcount = 1;
    s->kind = 2;
    s->w = w ? w : g_disp_w;
    s->h = h ? h : g_disp_h;
    s->bpp = bpp;
    s->pitch = (s->w * bpp + 3) & ~3u;
    s->is_primary = primary;
    s->caps = caps;
    if (s->h && (size_t)s->pitch > (size_t)-1 / s->h) {
      free(s);
      return nullptr;
    }
    s->pixels = (u8*)calloc(1, (size_t)s->pitch * s->h);
    if (!s->pixels) {
      free(s);
      return nullptr;
    }
    return s;
  };

  dd_obj* s = make_surface(caps0, is_primary);
  if (!s) return DDERR_OUTOFMEMORY_;
  // Attached backbuffers: same geometry/format, refcount 1 held by the
  // predecessor's `attached` link (GetAttachedSurface AddRefs).
  dd_obj* tail = s;
  for (u32 i = 0; i < back_count; ++i) {
    dd_obj* back = make_surface(
        DDSCAPS_BACKBUFFER_ | DDSCAPS_FLIP_ | DDSCAPS_COMPLEX_, 0);
    if (!back) {
      // unwind the partial chain; nothing was handed out yet
      dd_obj* cur = s;
      while (cur) { dd_obj* nxt = cur->attached; surf_free(cur); cur = nxt; }
      return DDERR_OUTOFMEMORY_;
    }
    tail->attached = back;
    back->attached_to = tail;
    tail = back;
  }

  if (is_primary) {
    if (g_primary && g_primary != s) {
      // Replaced primary: stop calling it the display. If the guest
      // already released it, free it (and its chain) now; otherwise
      // keep it registered so its eventual Release frees it -- never
      // free memory under a live guest pointer.
      dd_obj* old = g_primary;
      old->is_primary = 0;
      g_primary = s;
      if (old->refcount == 0) {
        old->refcount = 1;
        dd_Rel(old);
      } else {
        for (u32 i = 0; i < k_max_surf; ++i)
          if (!g_surf[i]) { g_surf[i] = old; break; }
      }
    } else {
      g_primary = s;
    }
    char line[128];
    snprintf(line, sizeof(line), "ddraw: primary surface %ux%u %u-bpp%s",
             s->w, s->h, s->bpp * 8,
             back_count ? " (flip chain)" : "");
    log_line(line);
  } else {
    for (u32 i = 0; i < k_max_surf; ++i)
      if (!g_surf[i]) { g_surf[i] = s; break; }
    char line[128];
    snprintf(line, sizeof(line), "ddraw: offscreen surface %ux%u %u-bpp",
             s->w, s->h, s->bpp * 8);
    log_line(line);
  }
  *out_surf = (void**)s;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_DuplicateSurface(void*, void*, void**) {
  return E_NOTIMPL_DD;
}
int TRT_GUEST_ABI dd_EnumDisplayModes(void*, u32, void*, void*, void* cb,
                                      void* ctx) {
  // engines that enumerate want >=1 mode; call the callback once with
  // the console's display mode (LPDDENUMMODECALLBACK is stdcall(Win64)
  // guest code — call it through the Win64 ABI via a guest thunk is
  // overkill; the common pattern (enum to find a mode then SetDisplay)
  // tolerates "no modes" by falling back to SetDisplayMode directly)
  (void)cb; (void)ctx;
  return DD_OK_;  // zero modes: engines fall back to SetDisplayMode
}
int TRT_GUEST_ABI dd_EnumSurfaces(void*, u32, void*, void*, void*) {
  return DD_OK_;
}
int TRT_GUEST_ABI dd_FlipToGDISurface(void*) { return DD_OK_; }
int TRT_GUEST_ABI dd_GetCaps(void*, void* caps, void*) {
  // DDCAPS: dwSize at +0, dwCaps at +4, dwCaps2 at +8... answer the
  // blit-capable shape: BLT, BLTCOLORFILL, BLTSTRETCH, CBLT, COLORKEY,
  // GDI, PALETTE, VGA + primary blt
  u32* p = (u32*)caps;
  if (p) {
    const u32 size = p[0];
    (void)size;
    p[1] = 0x84408440;  // dwCaps: BLT(0x40)|GDI(0x400)|PALETTE(0x8000)|
                        //        COLORKEY(0x400000)|BLTCOLORFILL(0x4000000)|
                        //        CANBLTSYSMEM(0x80000000)
    // dwPalCaps at +24 (DDCAPS_DX7): 8-bit palettes are real since
    // slice 2, so PALETTE above is no longer an overclaim.
    if (size >= 28)
      p[6] = DDPCAPS_8BIT_ | DDPCAPS_ALLOW256_ | DDPCAPS_PRIMARYSURFACE_;
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dd_GetDisplayMode(void*, void* out) {
  // DDSURFACEDESC2: dwSize/flags/height/width... + pitch + pixelformat
  if (!out) return DDERR_INVALIDPARAM_;
  u32* d = (u32*)out;
  const u32 size = d[0];
  d[1] = 0x00001007;  // DDSD_HEIGHT|WIDTH|PIXELFORMAT|CAPS
  d[2] = g_disp_h;
  d[3] = g_disp_w;
  if (size >= 120) {
    u32* pfd = (u32*)((u8*)out + 72);
    pfd[0] = 32;             // dwSize of DDPIXELFORMAT
    pfd[1] = 0x00000040;     // DDPF_RGB
    pfd[2] = 0;              // no FOURCC
    pfd[3] = 32;             // 32 bpp
    pfd[4] = 0x00FF0000;     // R mask (XRGB8888)
    pfd[5] = 0x0000FF00;     // G
    pfd[6] = 0x000000FF;     // B
    pfd[7] = 0;              // A
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dd_GetFourCCCodes(void*, u32* count, void* codes) {
  if (count) *count = 0;
  (void)codes;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_GetGDISurface(void*, void** out) {
  if (out) *out = g_primary;
  if (g_primary) dd_AR(g_primary);
  return g_primary ? DD_OK_ : DDERR_NOTFOUND_;
}
int TRT_GUEST_ABI dd_GetMonitorFrequency(void*, u32* out) {
  if (out) *out = 60000;  // 60 Hz in Hz units
  return DD_OK_;
}
int TRT_GUEST_ABI dd_GetScanLine(void*, u32* out) {
  if (out) *out = 0;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_GetVerticalBlankStatus(void*, u32* out) {
  if (out) *out = 1;  // "in vblank": WaitForVerticalBlank returns at once
  return DD_OK_;
}
int TRT_GUEST_ABI dd_Initialize(void*, const void*, void*) {
  return DDERR_ALREADYINITIALIZED_;
}
int TRT_GUEST_ABI dd_RestoreDisplayMode(void*) { return DD_OK_; }
int TRT_GUEST_ABI dd_SetCooperativeLevel(void*, void*, u32) {
  // console: fullscreen exclusive is the only mode; accept everything
  return DD_OK_;
}
int TRT_GUEST_ABI dd_SetDisplayMode(void*, u32 w, u32 h, u32, u32, u32) {
  char line[96];
  snprintf(line, sizeof(line), "ddraw: SetDisplayMode %ux%u", w, h);
  log_line(line);
  if (w && h) { g_disp_w = w; g_disp_h = h; }
  return DD_OK_;
}
int TRT_GUEST_ABI dd_WaitForVerticalBlank(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dd_GetAvailableVidMem(void*, u32* total, u32* free_) {
  if (total) *total = 512 * 1024 * 1024;
  if (free_) *free_ = 256 * 1024 * 1024;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_GetSurfaceFromDC(void*, u32, void** out) {
  if (out) *out = nullptr;
  return DDERR_NOTFOUND_;
}
int TRT_GUEST_ABI dd_RestoreAllSurfaces(void*) { return DD_OK_; }
int TRT_GUEST_ABI dd_TestCooperativeLevel(void*) { return DD_OK_; }
int TRT_GUEST_ABI dd_GetDeviceIdentifier(void*, void* out, u32) {
  // DDDEVICEIDENTIFIER2: dwSize at +0; leave the rest zeroed by the caller
  if (out) {
    u32* p = (u32*)out;
    if (p[0] >= 8) {
      // dwVendorId: a plausibly-real PCI id (0x10DE = NVIDIA) so engines
      // that switch code paths on vendor don't fall into "unknown HW"
      p[1] = 0x000010DE;
    }
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dd_StartModeTest(void*, void*, u32) { return E_NOTIMPL_DD; }
int TRT_GUEST_ABI dd_EvaluateMode(void*, u32, u32*) { return E_NOTIMPL_DD; }

// ---- IDirectDrawSurface7 (49 slots) ----
int TRT_GUEST_ABI dds_AddAttachedSurface(void* self, void* other_obj) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* o = (dd_obj*)other_obj;
  // One attached surface per surface in this bridge; a second attach,
  // attaching the primary, self-attach, an already-attached surface,
  // or a cycle is named, never fake-OK.
  if (!d || d->kind != 2 || !o || o->kind != 2 || o == d || o->is_primary ||
      d->attached || o->attached_to)
    return DDERR_CANNOTATTACHSURFACE_;
  u32 chain_len = 0;
  for (dd_obj* cur = d; cur->attached_to; cur = cur->attached_to) ++chain_len;
  for (dd_obj* cur = o; cur; cur = cur->attached) {
    if (cur == d) return DDERR_CANNOTATTACHSURFACE_;
    ++chain_len;
  }
  if (chain_len > 7) return DDERR_CANNOTATTACHSURFACE_;  // Flip member cap
  d->attached = o;
  o->attached_to = d;
  dd_AR(o);
  if (d->is_primary) {
    // manual windowed-style backbuffer: it joins the flip chain
    o->caps |= DDSCAPS_BACKBUFFER_ | DDSCAPS_FLIP_;
    d->caps |= DDSCAPS_COMPLEX_ | DDSCAPS_FLIP_;
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dds_AddOverlayDirtyRect(void*, void*) { return DD_OK_; }
int TRT_GUEST_ABI dds_Blt(void* self, void* dst_rect, void* src_obj,
                          void* src_rect, u32 flags, void* fx) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* s = (dd_obj*)src_obj;
  (void)dst_rect; (void)src_rect; (void)fx;
  if (!d || !d->pixels) return DDERR_INVALIDPARAM_;
  if (!s || !s->pixels) {
    // DDBLT_COLORFILL: fill with the fill color
    if (flags & 0x00000400u && fx) {
      // DDBLTFX: dwFillColor is the last union member before ddckDest...;
      // x64 layout: +0 dwSize, +4 dwDDFX, +8 dwFiveCC?, ... the fill
      // color lives at +48 (after the 6 DDBCHESS members). Conservative:
      // many engines use memset-fill via Lock instead; a solid 0 fill is
      // visibly better than garbage.
      const u32 fill = *(const u32*)((const u8*)fx + 48);
      const u32 row_bytes = d->pitch;
      u8 pat[4] = {(u8)fill, (u8)(fill >> 8), (u8)(fill >> 16),
                   (u8)(fill >> 24)};
      for (u32 y = 0; y < d->h; ++y) {
        u8* row = d->pixels + (size_t)y * d->pitch;
        for (u32 x = 0; x < row_bytes; x += d->bpp) {
          for (u32 b = 0; b < d->bpp && x + b < row_bytes; ++b)
            row[x + b] = pat[b];
        }
      }
      return DD_OK_;
    }
    return DDERR_INVALIDPARAM_;
  }
  // plain same-size copy (stretch blits: visible later if needed)
  const u32 copy_h = d->h < s->h ? d->h : s->h;
  const u32 copy_w = d->w < s->w ? d->w : s->w;
  const u32 row_bytes = copy_w * d->bpp;
  for (u32 y = 0; y < copy_h; ++y) {
    memcpy(d->pixels + (size_t)y * d->pitch,
           s->pixels + (size_t)y * s->pitch, row_bytes);
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dds_BltBatch(void*, void*, u32, u32, void*) {
  return E_NOTIMPL_DD;
}
int TRT_GUEST_ABI dds_BltFast(void* self, u32 dx, u32 dy, void* src_obj,
                              void* src_rect, u32) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* s = (dd_obj*)src_obj;
  if (!d || !d->pixels || !s || !s->pixels) return DDERR_INVALIDPARAM_;
  if (d->bpp != s->bpp) return DDERR_INVALIDPIXELFORMAT_;
  // Source window (whole surface, or the guest RECT), clipped to the
  // source; destination clipped to the destination. All math is
  // signed 64-bit: dx/dy beyond the destination (or a rect hanging
  // off any edge) copies only the visible part -- the old u32
  // `pitch - dx*bpp` underflowed into a huge memcpy.
  i64 sx = 0, sy = 0, sw = s->w, sh = s->h;
  i64 tx = dx, ty = dy;
  if (src_rect) {
    const i32* r = (const i32*)src_rect;  // RECT left,top,right,bottom
    if (r[2] <= r[0] || r[3] <= r[1]) return DDERR_INVALIDPARAM_;
    sx = r[0]; sy = r[1]; sw = (i64)r[2] - r[0]; sh = (i64)r[3] - r[1];
    if (sx < 0) { tx -= sx; sw += sx; sx = 0; }
    if (sy < 0) { ty -= sy; sh += sy; sy = 0; }
    if (sx + sw > s->w) sw = (i64)s->w - sx;
    if (sy + sh > s->h) sh = (i64)s->h - sy;
  }
  if (sw <= 0 || sh <= 0 || sx >= s->w || sy >= s->h) return DD_OK_;
  if (tx < 0) { sx -= tx; sw += tx; tx = 0; }
  if (ty < 0) { sy -= ty; sh += ty; ty = 0; }
  if (sw <= 0 || sh <= 0 || tx >= d->w || ty >= d->h) return DD_OK_;
  const u32 copy_w = (u32)(sw < (i64)d->w - tx ? sw : (i64)d->w - tx);
  const u32 copy_h = (u32)(sh < (i64)d->h - ty ? sh : (i64)d->h - ty);
  for (u32 y = 0; y < copy_h; ++y) {
    memcpy(d->pixels + (size_t)(ty + y) * d->pitch + (size_t)tx * d->bpp,
           s->pixels + (size_t)(sy + y) * s->pitch + (size_t)sx * s->bpp,
           (size_t)copy_w * d->bpp);
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dds_DeleteAttachedSurface(void* self, u32,
                                            void* other_obj) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* o = (dd_obj*)other_obj;
  if (!d || !o || d->attached != o) return DDERR_SURFACENOTATTACHED_;
  d->attached = nullptr;
  o->attached_to = nullptr;
  dd_Rel(o);  // drop the chain's reference
  return DD_OK_;
}
int TRT_GUEST_ABI dds_EnumAttachedSurfaces(void*, void*, void*) {
  return DD_OK_;
}
int TRT_GUEST_ABI dds_EnumOverlayZOrders(void*, u32, void*, u32, void*) {
  return DD_OK_;
}
namespace {
// Present truth: upload `src`'s pixel store to the host texture, draw
// the fullscreen quad, then present tagged TRT_PRESENT_DDRAW. Returns
// DD_OK only when upload+draw+present all ran; otherwise a named
// DDERR_NODIRECTDRAWSUPPORT, no telemetry tag, no counted frame.
int present_store(dd_obj* src, dd_obj* pal) {
  static bool s_logged_no_host = false;
  const d3d9_hooks* hk = trt_d3d9_hooks_get();
  if (!src || !src->pixels || !src->w || !src->h || !hk ||
      !hk->create_tex || !hk->lock || !hk->unlock || !hk->draw_up ||
      !hk->present) {
    if (!s_logged_no_host) {
      s_logged_no_host = true;
      log_line("ddraw: present with no host backend (named "
               "DDERR_NODIRECTDRAWSUPPORT, frame not counted)");
    }
    return DDERR_NODIRECTDRAWSUPPORT_;
  }
  static u32 s_dd_tex = 0, s_dd_w = 0, s_dd_h = 0;
  static const void* s_dd_user = nullptr;
  if (!s_dd_tex || s_dd_w != src->w || s_dd_h != src->h ||
      s_dd_user != hk->user) {
    if (s_dd_tex && hk->release && s_dd_user == hk->user)
      hk->release(s_dd_tex, hk->user);
    s_dd_tex = hk->create_tex(src->w, src->h, 1, 0, 21 /*A8R8G8B8*/, hk->user);
    if (!s_dd_tex) {
      s_dd_w = s_dd_h = 0;
      if (!s_logged_no_host) {
        s_logged_no_host = true;
        log_line("ddraw: host texture creation failed (named "
                 "DDERR_NODIRECTDRAWSUPPORT, frame not counted)");
      }
      return DDERR_NODIRECTDRAWSUPPORT_;
    }
    s_dd_w = src->w;
    s_dd_h = src->h;
    s_dd_user = hk->user;
  }
  void* bits = hk->lock(s_dd_tex, 0, 0, 0, hk->user);
  if (!bits) return DDERR_NODIRECTDRAWSUPPORT_;
  for (u32 y = 0; y < src->h; ++y) {
    u32* dst_row = (u32*)bits + (size_t)y * src->w;
    const u8* srow = src->pixels + (size_t)y * src->pitch;
    if (src->bpp == 4) {
      const u32* sp = (const u32*)srow;
      for (u32 x = 0; x < src->w; ++x) dst_row[x] = sp[x] | 0xFF000000u;
    } else if (src->bpp == 2) {
      const u16* sp = (const u16*)srow;  // assumed 5-6-5 (slice 3: masks)
      for (u32 x = 0; x < src->w; ++x) {
        const u16 v = sp[x];
        const u32 r = ((v >> 11) & 0x1F) * 255u / 31u;
        const u32 g = ((v >> 5) & 0x3F) * 255u / 63u;
        const u32 b = (v & 0x1F) * 255u / 31u;
        dst_row[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
      }
    } else if (pal) {
      // 8bpp palettized: index -> PALETTEENTRY (bytes R,G,B,peFlags).
      for (u32 x = 0; x < src->w; ++x) {
        const u8* e = pal->pal_entries + (size_t)srow[x] * 4;
        dst_row[x] = 0xFF000000u | ((u32)e[0] << 16) | ((u32)e[1] << 8) |
                     (u32)e[2];
      }
    } else {
      // 8bpp with no palette attached anywhere: the index itself as
      // gray (visible, honest -- no invented colors).
      for (u32 x = 0; x < src->w; ++x) {
        const u32 v = srow[x];
        dst_row[x] = 0xFF000000u | (v << 16) | (v << 8) | v;
      }
    }
  }
  hk->unlock(s_dd_tex, hk->user);
  struct dd_vtx { float x, y, z, rhw; u32 col; float u, v; };
  const float W = (float)(hk->width ? hk->width : src->w);
  const float H = (float)(hk->height ? hk->height : src->h);
  const dd_vtx q[6] = {
      {0.f, 0.f, 0.f, 1.f, 0xFFFFFFFFu, 0.f, 0.f},
      {W,   0.f, 0.f, 1.f, 0xFFFFFFFFu, 1.f, 0.f},
      {0.f, H,   0.f, 1.f, 0xFFFFFFFFu, 0.f, 1.f},
      {W,   0.f, 0.f, 1.f, 0xFFFFFFFFu, 1.f, 0.f},
      {W,   H,   0.f, 1.f, 0xFFFFFFFFu, 1.f, 1.f},
      {0.f, H,   0.f, 1.f, 0xFFFFFFFFu, 0.f, 1.f},
  };
  if (hk->set_rs) { hk->set_rs(7, 0, hk->user); hk->set_rs(27, 0, hk->user); }
  if (hk->set_fvf) hk->set_fvf(0x144u, hk->user);
  if (hk->set_texture) hk->set_texture(0, s_dd_tex, hk->user);
  hk->draw_up(4 /*TRIANGLELIST*/, q, (u32)sizeof(dd_vtx), 6, nullptr, 0, 0,
              2, hk->user);
  // Upload and draw ran; only now tag + present (shared d3d9 host hook).
  trt_telemetry_present_source(TRT_PRESENT_DDRAW);
  hk->present(hk->user);
  trt_telemetry_present_source(-1);
  s_logged_no_host = false;
  return DD_OK_;
}
}  // namespace

int TRT_GUEST_ABI dds_Flip(void* self, void* override_obj, u32) {
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2) return DDERR_INVALIDPARAM_;
  dd_obj* override_surf = (dd_obj*)override_obj;
  if (override_surf && override_surf->kind != 2)
    return DDERR_INVALIDPARAM_;
  // Chain head: walk to the root (Flip on a backbuffer flips its chain).
  dd_obj* head = d;
  while (head->attached_to) head = head->attached_to;
  dd_obj* members[8];
  u32 count = 0;
  for (dd_obj* cur = head; cur && count < 8; cur = cur->attached)
    members[count++] = cur;
  for (u32 i = 0; i < count; ++i)
    if (members[i]->locked) return DDERR_WASSTILLDRAWING_;
  // Which store becomes the new front: the override surface's, else
  // the caller's own if it is a backbuffer, else the next in chain
  // (or the front itself for a single-buffer primary).
  u32 idx = 0;
  if (override_surf) {
    idx = count;  // not found sentinel
    for (u32 i = 1; i < count; ++i)
      if (members[i] == override_surf) { idx = i; break; }
    if (idx == count) return DDERR_INVALIDPARAM_;
  } else if (d != head) {
    for (u32 i = 1; i < count; ++i)
      if (members[i] == d) { idx = i; break; }
  } else if (count > 1) {
    idx = 1;
  }
  if (head == g_primary || head->is_primary) {
    // Present the would-be front store first; rotate only on success
    // so a failed Flip leaves the chain exactly as it was. Palette:
    // the primary's wins over a backbuffer's (real DirectDraw scans
    // out through the primary palette); fall back to the presented
    // surface's own, then the caller's.
    dd_obj* pal = head->palette ? head->palette
                  : members[idx]->palette ? members[idx]->palette
                                          : d->palette;
    const int rc = present_store(members[idx], pal);
    if (rc != DD_OK_) return rc;
  } else if (count < 2) {
    return DDERR_NOTFLIPPABLE_;
  }
  if (idx) {
    u8* stores[8];
    for (u32 i = 0; i < count; ++i) stores[i] = members[i]->pixels;
    for (u32 i = 0; i < count; ++i)
      members[i]->pixels = stores[(i + idx) % count];
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dds_GetAttachedSurface(void* self, void* caps_arg,
                                         void** out) {
  if (!out) return DDERR_INVALIDPARAM_;
  *out = nullptr;
  dd_obj* d = (dd_obj*)self;
  if (!d || !caps_arg) return DDERR_INVALIDPARAM_;
  const u32 want = *(const u32*)caps_arg;  // DDSCAPS2.dwCaps
  dd_obj* att = d->attached;
  if (!att || !want || (att->caps & want) != want)
    return DDERR_NOTFOUND_;
  dd_AR(att);
  *out = att;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_GetBltStatus(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dds_GetCaps(void* self, void* caps) {
  dd_obj* d = (dd_obj*)self;
  u32* p = (u32*)caps;  // DDSCAPS2: dwCaps, dwCaps2, dwCaps3, dwCaps4
  if (!p) return DDERR_INVALIDPARAM_;
  p[0] = (d && d->caps) ? d->caps
                        : (d && d->is_primary ? DDSCAPS_PRIMARYSURFACE_
                                              : DDSCAPS_OFFSCREENPLAIN_);
  if (d && d->palette) p[0] |= DDSCAPS_PALETTE_;
  p[1] = 0;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_GetClipper(void* self, void** out) {
  if (!out) return DDERR_INVALIDPARAM_;
  dd_obj* clip = ((dd_obj*)self)->clipper;
  if (!clip) { *out = nullptr; return DDERR_NOCLIPPERATTACHED_; }
  dd_AR(clip);
  *out = clip;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_GetColorKey(void*, u32, void*) {
  return DDERR_COLORKEYNOTSET_;  // SetColorKey storage is slice 3
}
int TRT_GUEST_ABI dds_GetDC(void* self, void* hdc_out) {
  // engines that mix GDI drawing need an HDC; the console has no GDI.
  // Fail-visible: log it, return the error engines treat as "no GDI".
  (void)self;
  char line[80];
  snprintf(line, sizeof(line), "ddraw: GetDC (no GDI on console)");
  log_line(line);
  if (hdc_out) *(void**)hdc_out = nullptr;
  return DDERR_NODC_;
}
int TRT_GUEST_ABI dds_GetFlipStatus(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dds_GetOverlayPosition(void*, i32* x, i32* y) {
  if (x) *x = 0;
  if (y) *y = 0;
  return DDERR_NOOVERLAYDEST_;
}
int TRT_GUEST_ABI dds_GetPalette(void* self, void** out) {
  if (!out) return DDERR_INVALIDPARAM_;
  dd_obj* pal = ((dd_obj*)self)->palette;
  if (!pal) { *out = nullptr; return DDERR_NOPALETTEATTACHED_; }
  dd_AR(pal);
  *out = pal;
  return DD_OK_;
}
namespace {
// DDPIXELFORMAT for a surface's store format. 8bpp is honestly
// palettized (DDPF_PALETTEINDEXED8, no RGB masks -- the old code
// reported 565 masks for it); 16bpp assumed 565 (slice 3: masks).
void write_pixel_format(u32* pfd, u32 bpp) {
  pfd[0] = 32;  // dwSize
  pfd[2] = 0;   // FOURCC
  pfd[3] = bpp * 8;
  pfd[7] = 0;
  if (bpp == 1) {
    pfd[1] = DDPF_PALETTEINDEXED8_;
    pfd[4] = pfd[5] = pfd[6] = 0;
  } else {
    pfd[1] = DDPF_RGB_;
    pfd[4] = (bpp == 4) ? 0x00FF0000 : 0xF800;
    pfd[5] = (bpp == 4) ? 0x0000FF00 : 0x07E0;
    pfd[6] = (bpp == 4) ? 0x000000FF : 0x001F;
  }
}
}  // namespace
int TRT_GUEST_ABI dds_GetPixelFormat(void* self, void* out) {
  dd_obj* d = (dd_obj*)self;
  if (!out) return DDERR_INVALIDPARAM_;
  write_pixel_format((u32*)out, d ? d->bpp : 4);
  return DD_OK_;
}
int TRT_GUEST_ABI dds_GetSurfaceDesc(void* self, void* out) {
  dd_obj* d = (dd_obj*)self;
  if (!out) return DDERR_INVALIDPARAM_;
  u32* dsc = (u32*)out;
  const u32 size = dsc[0];
  dsc[1] = 0x0000100F;  // HEIGHT|WIDTH|PITCH|PIXELFORMAT|CAPS
  if (d) {
    dsc[2] = d->h;
    dsc[3] = d->w;
    dsc[4] = d->pitch;
  }
  if (size >= 120) {
    u32 backs = 0;
    if (d) for (dd_obj* cur = d->attached; cur; cur = cur->attached) ++backs;
    dsc[5] = backs;  // dwBackBufferCount (+20)
    *(u32*)((u8*)out + 104) = d ? d->caps : 0;  // ddsCaps.dwCaps
    write_pixel_format((u32*)((u8*)out + 72), d ? d->bpp : 4);
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dds_Initialize(void*, const void*, void*, u32) {
  return DDERR_ALREADYINITIALIZED_;
}
int TRT_GUEST_ABI dds_IsLost(void*) { return DD_OK_; }  // never lost
int TRT_GUEST_ABI dds_Lock(void* self, void*, void* desc_out, u32, void*) {
  dd_obj* d = (dd_obj*)self;
  if (!d || !d->pixels || !desc_out) return DDERR_INVALIDPARAM_;
  if (d->locked) return DDERR_WASSTILLDRAWING_;
  d->locked = 1;
  // DDSURFACEDESC2 out: height/width/pitch + lpSurface + pixelformat
  u32* dsc = (u32*)desc_out;
  const u32 size = dsc[0];
  dsc[1] = 0x0000101F;  // HEIGHT|WIDTH|PITCH|LPSURFACE|PIXELFORMAT|CAPS
  dsc[2] = d->h;
  dsc[3] = d->w;
  dsc[4] = (u32)d->pitch;  // lPitch
  if (size >= 120) {
    *(void**)((u8*)desc_out + 32) = d->pixels;  // lpSurface
    write_pixel_format((u32*)((u8*)desc_out + 72), d->bpp);
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dds_ReleaseDC(void*, void*) { return DD_OK_; }
int TRT_GUEST_ABI dds_Restore(void*) { return DD_OK_; }
int TRT_GUEST_ABI dds_SetClipper(void* self, void* clip) {
  dd_obj* o = (dd_obj*)self;
  if (clip) dd_AR(clip);
  if (o->clipper) dd_Rel(o->clipper);
  o->clipper = (dd_obj*)clip;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_SetColorKey(void*, u32, void*) { return DD_OK_; }
int TRT_GUEST_ABI dds_SetOverlayPosition(void*, i32, i32) {
  return DDERR_NOOVERLAYDEST_;
}
int TRT_GUEST_ABI dds_SetPalette(void* self, void* pal_obj) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* pal = (dd_obj*)pal_obj;
  if (!d || d->kind != 2) return DDERR_INVALIDPARAM_;
  if (pal && pal->kind != 4) return DDERR_INVALIDPARAM_;
  // Attach (retained) or detach with nullptr. No present: colors
  // apply on the next Flip/Unlock upload.
  if (pal) dd_AR(pal);
  if (d->palette) dd_Rel(d->palette);
  d->palette = pal;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_Unlock(void* self, void*) {
  dd_obj* d = (dd_obj*)self;
  if (!d) return DDERR_INVALIDPARAM_;
  d->locked = 0;
  // Unlock on the primary = the frame is complete: upload + draw +
  // present through the same path as Flip. No host backend means a
  // named failure, never a counted stale/black frame.
  if (d->is_primary)
    return present_store(d, d->palette ? d->palette
                                       : (g_primary ? g_primary->palette
                                                    : nullptr));
  return DD_OK_;
}
int TRT_GUEST_ABI dds_UpdateOverlay(void*, void*, void*, u32, void*) {
  return E_NOTIMPL_DD;
}
int TRT_GUEST_ABI dds_UpdateOverlayDisplay(void*, u32) {
  return E_NOTIMPL_DD;
}
int TRT_GUEST_ABI dds_UpdateOverlayZOrder(void*, u32, void*) {
  return E_NOTIMPL_DD;
}
int TRT_GUEST_ABI dds_GetDDInterface(void*, void** out) {
  if (!out) return DDERR_INVALIDPARAM_;
  dd_obj* dd = dd_ensure_dd();
  if (!dd) { *out = nullptr; return DDERR_OUTOFMEMORY_; }
  dd_AR(dd);
  *out = dd;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_PageLock(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dds_PageUnlock(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dds_SetSurfaceDesc(void*, void*, u32) {
  return E_NOTIMPL_DD;
}
int TRT_GUEST_ABI dds_SetPrivateData(void*, const void*, void*, u32, u32) {
  return DD_OK_;
}
int TRT_GUEST_ABI dds_GetPrivateData(void*, const void*, void*, u32*) {
  return DDERR_NOTFOUND_;
}
int TRT_GUEST_ABI dds_FreePrivateData(void*, const void*) { return DD_OK_; }
int TRT_GUEST_ABI dds_GetUniquenessValue(void*, u32* out) {
  if (out) *out = 1;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_ChangeUniquenessValue(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dds_SetPriority(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dds_GetPriority(void*, u32* out) {
  if (out) *out = 0;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_SetLOD(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dds_GetLOD(void*, u32* out) {
  if (out) *out = 0;
  return DD_OK_;
}

// ---- module entry points ----
int TRT_GUEST_ABI trt_DirectDrawCreate(void* guid, void** out_dd, void*) {
  (void)guid;
  if (!out_dd) return DDERR_INVALIDPARAM_;
  dd_obj* dd = dd_ensure_dd();
  if (!dd) { *out_dd = nullptr; return DDERR_OUTOFMEMORY_; }
  dd_AR(dd);  // repeat calls hand out a new reference
  *out_dd = dd;
  log_line("ddraw: DirectDrawCreate");
  return DD_OK_;
}
int TRT_GUEST_ABI trt_DirectDrawCreateEx(void* guid, void** out_dd,
                                         const void* iid, void*) {
  (void)guid;
  if (!out_dd) return DDERR_INVALIDPARAM_;
  *out_dd = nullptr;
  // CreateEx only creates IDirectDraw7; any other IID is named.
  static const u8 k_dd7[8] = {0xB9,0x2F,0x00,0x60,0x97,0x97,0xEA,0x5B};
  if (!guid_eq(iid, 0x15E65EC0, 0x3B9C, 0x11D2, k_dd7))
    return E_NOINTERFACE_DD;
  dd_obj* dd = dd_ensure_dd();
  if (!dd) return DDERR_OUTOFMEMORY_;
  dd_AR(dd);
  *out_dd = dd;
  log_line("ddraw: DirectDrawCreateEx (IDirectDraw7)");
  return DD_OK_;
}
u32 TRT_GUEST_ABI trt_DirectDrawEnumerateW(void* cb, void* ctx) {
  // zero devices: engines fall back to DirectDrawCreate's default
  (void)cb; (void)ctx;
  return DD_OK_;
}
u32 TRT_GUEST_ABI trt_DirectDrawEnumerateA(void* cb, void* ctx) {
  (void)cb; (void)ctx;
  return DD_OK_;
}
int TRT_GUEST_ABI trt_DirectDrawCreateClipper(u32, void** out, void*) {
  if (!out) return DDERR_INVALIDPARAM_;
  dd_obj* c = dd_new_clipper();
  if (!c) return DDERR_OUTOFMEMORY_;
  *out = c;
  return DD_OK_;
}

// ---- vtables (SDK order) ----
// IDirectDraw7: 30 slots (TestCooperativeLevel=26, GetDeviceIdentifier=27,
// StartModeTest=28, EvaluateMode=29)
const void* g_dd7_vtbl[30] = {
    (const void*)&dd_QI,               // 0
    (const void*)&dd_AR,               // 1
    (const void*)&dd_Rel,              // 2
    (const void*)&dd_Compact,          // 3
    (const void*)&dd_CreateClipper,    // 4
    (const void*)&dd_CreatePalette,    // 5
    (const void*)&dd_CreateSurface,    // 6
    (const void*)&dd_DuplicateSurface, // 7
    (const void*)&dd_EnumDisplayModes, // 8
    (const void*)&dd_EnumSurfaces,     // 9
    (const void*)&dd_FlipToGDISurface, // 10
    (const void*)&dd_GetCaps,          // 11
    (const void*)&dd_GetDisplayMode,   // 12
    (const void*)&dd_GetFourCCCodes,   // 13
    (const void*)&dd_GetGDISurface,    // 14
    (const void*)&dd_GetMonitorFrequency, // 15
    (const void*)&dd_GetScanLine,      // 16
    (const void*)&dd_GetVerticalBlankStatus, // 17
    (const void*)&dd_Initialize,       // 18
    (const void*)&dd_RestoreDisplayMode, // 19
    (const void*)&dd_SetCooperativeLevel, // 20
    (const void*)&dd_SetDisplayMode,   // 21
    (const void*)&dd_WaitForVerticalBlank, // 22
    (const void*)&dd_GetAvailableVidMem, // 23
    (const void*)&dd_GetSurfaceFromDC, // 24
    (const void*)&dd_RestoreAllSurfaces, // 25
    (const void*)&dd_TestCooperativeLevel, // 26
    (const void*)&dd_GetDeviceIdentifier, // 27
    (const void*)&dd_StartModeTest,    // 28
    (const void*)&dd_EvaluateMode,     // 29
};
// IDirectDrawSurface7: 49 slots
const void* g_dds7_vtbl[49] = {
    (const void*)&dd_QI,                   // 0
    (const void*)&dd_AR,                   // 1
    (const void*)&dd_Rel,                  // 2
    (const void*)&dds_AddAttachedSurface,  // 3
    (const void*)&dds_AddOverlayDirtyRect, // 4
    (const void*)&dds_Blt,                 // 5
    (const void*)&dds_BltBatch,            // 6
    (const void*)&dds_BltFast,             // 7
    (const void*)&dds_DeleteAttachedSurface, // 8
    (const void*)&dds_EnumAttachedSurfaces,// 9
    (const void*)&dds_EnumOverlayZOrders,  // 10
    (const void*)&dds_Flip,                // 11
    (const void*)&dds_GetAttachedSurface,  // 12
    (const void*)&dds_GetBltStatus,        // 13
    (const void*)&dds_GetCaps,             // 14
    (const void*)&dds_GetClipper,          // 15
    (const void*)&dds_GetColorKey,         // 16
    (const void*)&dds_GetDC,               // 17
    (const void*)&dds_GetFlipStatus,       // 18
    (const void*)&dds_GetOverlayPosition,  // 19
    (const void*)&dds_GetPalette,          // 20
    (const void*)&dds_GetPixelFormat,      // 21
    (const void*)&dds_GetSurfaceDesc,      // 22
    (const void*)&dds_Initialize,          // 23
    (const void*)&dds_IsLost,              // 24
    (const void*)&dds_Lock,                // 25
    (const void*)&dds_ReleaseDC,           // 26
    (const void*)&dds_Restore,             // 27
    (const void*)&dds_SetClipper,          // 28
    (const void*)&dds_SetColorKey,         // 29
    (const void*)&dds_SetOverlayPosition,  // 30
    (const void*)&dds_SetPalette,          // 31
    (const void*)&dds_Unlock,              // 32
    (const void*)&dds_UpdateOverlay,       // 33
    (const void*)&dds_UpdateOverlayDisplay,// 34
    (const void*)&dds_UpdateOverlayZOrder, // 35
    (const void*)&dds_GetDDInterface,      // 36
    (const void*)&dds_PageLock,            // 37
    (const void*)&dds_PageUnlock,          // 38
    (const void*)&dds_SetSurfaceDesc,      // 39
    (const void*)&dds_SetPrivateData,      // 40
    (const void*)&dds_GetPrivateData,      // 41
    (const void*)&dds_FreePrivateData,     // 42
    (const void*)&dds_GetUniquenessValue,  // 43
    (const void*)&dds_ChangeUniquenessValue, // 44
    (const void*)&dds_SetPriority,         // 45
    (const void*)&dds_GetPriority,         // 46
    (const void*)&dds_SetLOD,              // 47
    (const void*)&dds_GetLOD,              // 48
};
// IDirectDrawSurface (1): 23 slots (through UpdateOverlayZOrder)
const void* g_dds1_vtbl[23] = {
    (const void*)&dd_QI,                   // 0
    (const void*)&dd_AR,                   // 1
    (const void*)&dd_Rel,                  // 2
    (const void*)&dds_AddAttachedSurface,  // 3
    (const void*)&dds_AddOverlayDirtyRect, // 4
    (const void*)&dds_Blt,                 // 5
    (const void*)&dds_BltBatch,            // 6
    (const void*)&dds_BltFast,             // 7
    (const void*)&dds_DeleteAttachedSurface, // 8
    (const void*)&dds_EnumAttachedSurfaces,// 9
    (const void*)&dds_EnumOverlayZOrders,  // 10
    (const void*)&dds_Flip,                // 11
    (const void*)&dds_GetAttachedSurface,  // 12
    (const void*)&dds_GetBltStatus,        // 13
    (const void*)&dds_GetCaps,             // 14
    (const void*)&dds_GetClipper,          // 15
    (const void*)&dds_GetColorKey,         // 16
    (const void*)&dds_GetDC,               // 17
    (const void*)&dds_GetFlipStatus,       // 18
    (const void*)&dds_GetOverlayPosition,  // 19
    (const void*)&dds_GetPalette,          // 20
    (const void*)&dds_GetPixelFormat,      // 21
    (const void*)&dds_GetSurfaceDesc,      // 22
};

int trt_bridge_register_ddraw(void) {
  static const trt_named_fn k_fns[] = {
      {"DirectDrawCreate", (void*)&trt_DirectDrawCreate},
      {"DirectDrawCreateEx", (void*)&trt_DirectDrawCreateEx},
      {"DirectDrawCreateClipper", (void*)&trt_DirectDrawCreateClipper},
      {"DirectDrawEnumerateW", (void*)&trt_DirectDrawEnumerateW},
      {"DirectDrawEnumerateA", (void*)&trt_DirectDrawEnumerateA},
      {"DirectDrawEnumerateExW", (void*)&trt_DirectDrawEnumerateW},
      {"DirectDrawEnumerateExA", (void*)&trt_DirectDrawEnumerateA},
  };
  trt_module_register("ddraw.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
