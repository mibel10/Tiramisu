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
// Blt (R16 slice 3): dst/src rects with nearest-neighbor stretch,
// KEYSRC/KEYDEST against stored SetColorKey state plus DDBLTFX
// overrides, mirror L/R + U/D, COLORFILL into the dst rect with
// dwFillColor read at the ABI-correct DDBLTFX offset (x64 +104,
// x86 +80, chosen by dwSize), clipper cliplist intersection, BltFast
// src rect + SRCCOLORKEY/DESTCOLORKEY + negative/partial clipping,
// and format conversion 8/16(555+565 by masks)/24/32 both ways.
// Unsupported ROP/alpha/z/rotation flags are named DDERR_UNSUPPORTED,
// never a silent plain copy.
// Desc ABI / enumeration / caps honesty (R16 slice 4): DDSURFACEDESC
// parsing and writing is keyed by dwSize -- 108 (v1 x86), 116 (v1 x64),
// 120 (legacy packed guest corpus), 124 (DESC2 x86), 136 (DESC2 x64);
// an unknown dwSize is DDERR_INVALIDPARAMS, never a guessed layout.
// EnumDisplayModes and DirectDrawEnumerate invoke the guest callback
// (trt_call_guest) with real modes / the one device. GetAvailableVidMem
// takes the real (caps,total,free) signature and reports surface
// accounting, not invented VRAM. GetDeviceIdentifier writes the honest
// Tiramisu identity at the real DDDEVICEIDENTIFIER2 offsets (vendor id
// at +1032, zero -- no fake NVIDIA). GetCaps zero-fills the whole
// DDCAPS the guest sized and claims only implemented bits.
// GetDC / overlay / gamma (R16 slice 5): GetDC hands out a real GDI
// DC record (the same record space user32 GetDC uses) whose raster
// surface is synced in from the surface store at GetDC and synced
// back at ReleaseDC, so GDI drawing (SetPixel/TextOut/Rectangle/...)
// lands in the surface and presents on the next Flip/Unlock; format
// conversion goes through the blit decode/encode pair (8bpp via the
// palette, nearest-entry on the way back). A second GetDC is
// DDERR_DCALREADYCREATED, Lock/Flip/Blt while a DC is out is
// DDERR_WASSTILLDRAWING, ReleaseDC of a foreign DC is DDERR_NODC.
// Overlays are software-composited into the present upload in
// z-order (src/dest colorkey, constant-alpha, mirror, stretch);
// UpdateOverlay SHOW/HIDE/position/z-order and SetGammaRamp attempt
// an immediate present of the front store when a host backend exists
// (a real upload+draw+present, counted) and otherwise store state
// for the next Flip -- never a counted frame that did not run.
// Unsupported overlay alpha/bob/autoflip/interleaved flags are named
// DDERR_UNSUPPORTED with state unchanged; FOURCC/YUV overlay formats
// stay DDERR_INVALIDPIXELFORMAT (no OVERLAYFOURCC cap). Gamma is
// IDirectDrawGammaControl QI'd from the primary only, identity by
// default, applied per-channel after overlay composite in the
// present upload; DDSGR_CALIBRATE is named unsupported (no
// CANCALIBRATEGAMMA cap). Caps claim GDI|OVERLAY|OVERLAYSTRETCH and
// COLORCONTROLPRIMARY only because all three are now backed.
#include "bridge_ddraw.h"
#include "bridge_d3d9.h"
#include "bridge_gdi.h"
#include "bridge_user32.h"
#include "gdi_raster.h"
#include "images.h"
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
constexpr int DDERR_NOTAOVERLAYSURFACE_ = (int)0x88760244; // 580
constexpr int DDERR_DCALREADYCREATED_ = (int)0x8876026C;   // 620
// DDSCAPS bits used here.
constexpr u32 DDSCAPS_BACKBUFFER_ = 0x00000004;
constexpr u32 DDSCAPS_COMPLEX_ = 0x00000008;
constexpr u32 DDSCAPS_FLIP_ = 0x00000010;
constexpr u32 DDSCAPS_OFFSCREENPLAIN_ = 0x00000040;
constexpr u32 DDSCAPS_PRIMARYSURFACE_ = 0x00000200;
constexpr u32 DDSCAPS_PALETTE_ = 0x00000100;
constexpr u32 DDSCAPS_OVERLAY_ = 0x00000080;
constexpr u32 DDSCAPS_SYSTEMMEMORY_ = 0x00000800;
// DDOVER flags (ddraw.h).
constexpr u32 DDOVER_ALPHADEST_ = 0x00000001;
constexpr u32 DDOVER_ALPHADESTCONSTOVERRIDE_ = 0x00000002;
constexpr u32 DDOVER_ALPHADESTNEG_ = 0x00000004;
constexpr u32 DDOVER_ALPHADESTSURFACEOVERRIDE_ = 0x00000008;
constexpr u32 DDOVER_ALPHAEDGEBLEND_ = 0x00000010;
constexpr u32 DDOVER_ALPHASRC_ = 0x00000020;
constexpr u32 DDOVER_ALPHASRCCONSTOVERRIDE_ = 0x00000040;
constexpr u32 DDOVER_ALPHASRCNEG_ = 0x00000080;
constexpr u32 DDOVER_ALPHASRCSURFACEOVERRIDE_ = 0x00000100;
constexpr u32 DDOVER_HIDE_ = 0x00000200;
constexpr u32 DDOVER_KEYDEST_ = 0x00000400;
constexpr u32 DDOVER_KEYDESTOVERRIDE_ = 0x00000800;
constexpr u32 DDOVER_KEYSRC_ = 0x00001000;
constexpr u32 DDOVER_KEYSRCOVERRIDE_ = 0x00002000;
constexpr u32 DDOVER_SHOW_ = 0x00004000;
constexpr u32 DDOVER_ADDDIRTYRECT_ = 0x00008000;
constexpr u32 DDOVER_REFRESHDIRTYRECTS_ = 0x00010000;
constexpr u32 DDOVER_REFRESHALL_ = 0x00020000;
constexpr u32 DDOVER_DDFX_ = 0x00080000;
constexpr u32 DDOVER_AUTOFLIP_ = 0x00100000;
constexpr u32 DDOVER_BOB_ = 0x00200000;
constexpr u32 DDOVER_OVERRIDEBOBWEAVE_ = 0x00400000;
constexpr u32 DDOVER_INTERLEAVED_ = 0x00800000;
constexpr u32 DDOVER_MIRRORLEFTRIGHT_ = 0x01000000;
constexpr u32 DDOVER_MIRRORUPDOWN_ = 0x02000000;
constexpr u32 DDOVER_UNSUPPORTED_ =
    DDOVER_ALPHADEST_ | DDOVER_ALPHADESTCONSTOVERRIDE_ |
    DDOVER_ALPHADESTNEG_ | DDOVER_ALPHADESTSURFACEOVERRIDE_ |
    DDOVER_ALPHAEDGEBLEND_ | DDOVER_ALPHASRC_ | DDOVER_ALPHASRCNEG_ |
    DDOVER_ALPHASRCSURFACEOVERRIDE_ | DDOVER_AUTOFLIP_ | DDOVER_BOB_ |
    DDOVER_OVERRIDEBOBWEAVE_ | DDOVER_INTERLEAVED_;
constexpr u32 DDOVER_KNOWN_ = DDOVER_UNSUPPORTED_ |
    DDOVER_ALPHASRCCONSTOVERRIDE_ | DDOVER_HIDE_ | DDOVER_KEYDEST_ |
    DDOVER_KEYDESTOVERRIDE_ | DDOVER_KEYSRC_ | DDOVER_KEYSRCOVERRIDE_ |
    DDOVER_SHOW_ | DDOVER_ADDDIRTYRECT_ | DDOVER_REFRESHDIRTYRECTS_ |
    DDOVER_REFRESHALL_ | DDOVER_DDFX_ | DDOVER_MIRRORLEFTRIGHT_ |
    DDOVER_MIRRORUPDOWN_;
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
constexpr int DDERR_UNSUPPORTED_ = (int)0x80004025;  // DDERR_UNSUPPORTED
// DDBLT flags (ddraw.h).
constexpr u32 DDBLT_ALPHADEST_ = 0x00000001;
constexpr u32 DDBLT_ALPHADESTCONSTOVERRIDE_ = 0x00000002;
constexpr u32 DDBLT_ALPHADESTNEG_ = 0x00000004;
constexpr u32 DDBLT_ALPHADESTSURFACEOVERRIDE_ = 0x00000008;
constexpr u32 DDBLT_ALPHAEDGEBLEND_ = 0x00000010;
constexpr u32 DDBLT_ALPHASRC_ = 0x00000020;
constexpr u32 DDBLT_ALPHASRCCONSTOVERRIDE_ = 0x00000040;
constexpr u32 DDBLT_ALPHASRCNEG_ = 0x00000080;
constexpr u32 DDBLT_ALPHASRCSURFACEOVERRIDE_ = 0x00000100;
constexpr u32 DDBLT_COLORFILL_ = 0x00000400;
constexpr u32 DDBLT_DDFX_ = 0x00000800;
constexpr u32 DDBLT_DDROPS_ = 0x00001000;
constexpr u32 DDBLT_KEYDEST_ = 0x00002000;
constexpr u32 DDBLT_KEYDESTOVERRIDE_ = 0x00004000;
constexpr u32 DDBLT_KEYSRC_ = 0x00008000;
constexpr u32 DDBLT_KEYSRCOVERRIDE_ = 0x00010000;
constexpr u32 DDBLT_ROP_ = 0x00020000;
constexpr u32 DDBLT_ROTATIONANGLE_ = 0x00040000;
constexpr u32 DDBLT_ZBUFFER_ = 0x00080000;
constexpr u32 DDBLT_ZBUFFERDESTCONSTOVERRIDE_ = 0x00100000;
constexpr u32 DDBLT_ZBUFFERDESTOVERRIDE_ = 0x00200000;
constexpr u32 DDBLT_ZBUFFERSRCOVERRIDE_ = 0x00400000;
constexpr u32 DDBLT_WAIT_ = 0x01000000;
constexpr u32 DDBLT_DEPTHFILL_ = 0x02000000;
constexpr u32 DDBLT_DONOTWAIT_ = 0x08000000;
constexpr u32 DDBLT_UNSUPPORTED_ =
    DDBLT_ALPHADEST_ | DDBLT_ALPHADESTCONSTOVERRIDE_ | DDBLT_ALPHADESTNEG_ |
    DDBLT_ALPHADESTSURFACEOVERRIDE_ | DDBLT_ALPHAEDGEBLEND_ | DDBLT_ALPHASRC_ |
    DDBLT_ALPHASRCCONSTOVERRIDE_ | DDBLT_ALPHASRCNEG_ |
    DDBLT_ALPHASRCSURFACEOVERRIDE_ | DDBLT_DDROPS_ | DDBLT_ROTATIONANGLE_ |
    DDBLT_ZBUFFER_ | DDBLT_ZBUFFERDESTCONSTOVERRIDE_ |
    DDBLT_ZBUFFERDESTOVERRIDE_ | DDBLT_ZBUFFERSRCOVERRIDE_ | DDBLT_DEPTHFILL_;
constexpr u32 DDBLT_KNOWN_ = DDBLT_UNSUPPORTED_ | DDBLT_COLORFILL_ |
    DDBLT_DDFX_ | DDBLT_KEYDEST_ | DDBLT_KEYDESTOVERRIDE_ | DDBLT_KEYSRC_ |
    DDBLT_KEYSRCOVERRIDE_ | DDBLT_ROP_ | DDBLT_WAIT_ | DDBLT_DONOTWAIT_;
// DDBLTFX dwDDFX bits.
[[maybe_unused]] constexpr u32 DDBLTFX_ARITHSTRETCHY_ = 0x00000001;
constexpr u32 DDBLTFX_MIRRORLEFTRIGHT_ = 0x00000002;
constexpr u32 DDBLTFX_MIRRORUPDOWN_ = 0x00000004;
[[maybe_unused]] constexpr u32 DDBLTFX_NOTEARING_ = 0x00000008;
constexpr u32 DDBLTFX_UNSUPPORTED_ = 0x00000010 | 0x00000020 | 0x00000040 |
                                     0x00000080 | 0x00000100;  // rotate/z
// DDBLTFAST flags.
constexpr u32 DDBLTFAST_SRCCOLORKEY_ = 0x00000001;
constexpr u32 DDBLTFAST_DESTCOLORKEY_ = 0x00000002;
constexpr u32 DDBLTFAST_NOCOLORKEY_ = 0x00000008;
constexpr u32 DDBLTFAST_WAIT_ = 0x00000010;
constexpr u32 DDBLTFAST_DONOTWAIT_ = 0x00000020;
// DDCKEY flags for SetColorKey/GetColorKey.
constexpr u32 DDCKEY_COLORSPACE_ = 0x00000001;
constexpr u32 DDCKEY_DESTBLT_ = 0x00000002;
constexpr u32 DDCKEY_DESTOVERLAY_ = 0x00000004;
constexpr u32 DDCKEY_SRCBLT_ = 0x00000008;
constexpr u32 DDCKEY_SRCOVERLAY_ = 0x00000010;
constexpr u32 SRCCOPY_ROP_ = 0x00CC0020;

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
  u32 kind;  // 1 = DirectDraw, 2 = surface, 3 = clipper, 4 = palette,
             // 5 = gamma control (gamma_surf = its primary)
  // surface state
  u8* pixels;
  u32 w, h, bpp;     // bpp = bytes per pixel (1, 2, 3 or 4)
  u32 pitch;
  u32 bits;          // 8, 16, 24 or 32
  u32 rmask, gmask, bmask, amask;  // 0 for 8bpp palettized
  // stored colorkeys (SetColorKey); lo..hi is the colorspace range
  u32 ck_src_lo, ck_src_hi, ck_src_set;
  u32 ck_dst_lo, ck_dst_hi, ck_dst_set;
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
  void* dc_hdc;       // surface only: outstanding GetDC DC, or nullptr
  // overlay state (surface with DDSCAPS_OVERLAY)
  dd_obj* ov_dest;    // retained destination (usually the primary)
  i32 ov_src[4];      // src rect l,t,r,b
  i32 ov_dst[4];      // dst rect l,t,r,b
  u32 ov_visible;
  u32 ov_alpha;       // constant alpha 0..255, 255 = opaque
  u32 ov_ks_lo, ov_ks_hi, ov_ks_set;
  u32 ov_kd_lo, ov_kd_hi, ov_kd_set;
  u32 ov_mirror_lr, ov_mirror_ud;
  u32 ov_dirty;       // dirty-rect count (composite is whole-surface)
  // gamma state (primary surface): DDGAMMARAMP red/green/blue x256
  u16 gamma[3 * 256];
  u32 gamma_set;
  dd_obj* gamma_surf;  // kind 5 only; retained
  // palette state (kind 4): 256 PALETTEENTRYs, bytes R,G,B,peFlags
  u32 pal_caps;       // DDPCAPS the palette was created with
  u8 pal_entries[256 * 4];
};

// ---- surfaces ----
constexpr u32 k_max_surf = 128;
dd_obj* g_surf[k_max_surf];  // raw pointers; freed on Release

// the primary surface singleton (created lazily on first CreateSurface)
dd_obj* g_primary = nullptr;

// Visible-capable overlays in back-to-front z-order (last = front).
// Registered on first successful UpdateOverlay, removed on Release.
constexpr u32 k_max_overlays = 16;
dd_obj* g_overlays[k_max_overlays];
u32 g_overlay_count = 0;
namespace {
void dd_dc_teardown(dd_obj* s);      // sync back + free outstanding DC
void dd_overlay_detach(dd_obj* s);   // unregister + drop ov_dest
u32 dd_visible_overlays() {
  u32 n = 0;
  for (u32 i = 0; i < g_overlay_count; ++i)
    if (g_overlays[i]->ov_visible) ++n;
  return n;
}
}  // namespace

// ---- DDSURFACEDESC layout, keyed by dwSize (R16 slice 4) ----
// Common head on every layout: dwSize+0 dwFlags+4 dwHeight+8
// dwWidth+12 lPitch+16 dwBackBufferCount+20 dwRefreshRate+24
// dwAlphaBitDepth+28 dwReserved+32. Then lpSurface / ddpfPixelFormat /
// ddsCaps move with pointer width and DESC2's DDSCAPS2+texture stage:
//   108 v1 x86:    lp+36 pf+72  caps+104 (DDSCAPS, 4 bytes)
//   116 v1 x64:    lp+40 pf+80  caps+112
//   120 legacy:    lp+32 pf+72  caps+104 (packed guest corpus)
//   124 DESC2 x86: lp+36 pf+72  caps+104 (DDSCAPS2, 16 bytes)
//   136 DESC2 x64: lp+40 pf+80  caps+112
struct desc_layout {
  u32 size;
  u32 lp_off;
  u32 pf_off;
  u32 caps_off;
};
bool desc_layout_for(u32 size, desc_layout* out) {
  switch (size) {
    case 108: *out = {108, 36, 72, 104}; return true;
    case 116: *out = {116, 40, 80, 112}; return true;
    case 120: *out = {120, 32, 72, 104}; return true;
    case 124: *out = {124, 36, 72, 104}; return true;
    case 136: *out = {136, 40, 80, 112}; return true;
    default: return false;
  }
}
// DDPIXELFORMAT words for a store format (8bpp honestly palettized).
void pf_words(u32 bits, u32 rm, u32 gm, u32 bm, u32 am, u32 pf[8]) {
  pf[0] = 32;  // dwSize
  pf[2] = 0;   // no FOURCC
  pf[3] = bits;
  if (bits == 8) {
    pf[1] = DDPF_PALETTEINDEXED8_;
    pf[4] = pf[5] = pf[6] = pf[7] = 0;
  } else {
    pf[1] = DDPF_RGB_ | (am ? 0x00000001u : 0u);  // DDPF_ALPHAPIXELS
    pf[4] = rm; pf[5] = gm; pf[6] = bm; pf[7] = am;
  }
}
// Zero-fill the whole desc at its declared size, then write the fields
// at that layout's offsets. Nothing of the guest's prior garbage (or
// a previous layout's fields) survives.
void desc_write(void* out, const desc_layout& lay, u32 flags, u32 h, u32 w,
                u32 pitch, u32 back_count, u32 refresh, void* lp, u32 caps,
                const u32 pf[8]) {
  memset(out, 0, lay.size);
  u32* d = (u32*)out;
  d[0] = lay.size;
  d[1] = flags;
  d[2] = h;
  d[3] = w;
  d[4] = pitch;
  d[5] = back_count;
  d[6] = refresh;  // dwRefreshRate (union with dwMipMapCount)
  if (lp) *(void**)((u8*)out + lay.lp_off) = lp;
  memcpy((u8*)out + lay.pf_off, pf, 32);
  *(u32*)((u8*)out + lay.caps_off) = caps;  // caps2/3/4 stay zero
}
static dd_obj* g_dd = nullptr;  // the one DirectDraw object (DD7 vtbl)

// ---- vtables (defined at the bottom, SDK order) ----
extern const void* g_dd7_vtbl[30];
extern const void* g_dds7_vtbl[49];
extern const void* g_dds1_vtbl[23];
extern const void* g_ddgamma_vtbl[5];
u32 TRT_GUEST_ABI dd_AR(void* self);  // defined with IUnknown below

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
// slice 2; GammaControl is real since slice 5, from the primary
// surface only; IDirect3D7 stays E_NOINTERFACE.)
int TRT_GUEST_ABI dd_QI(void* self, const void* iid, void** ppv) {
  if (!ppv) return DDERR_INVALIDPARAM_;
  *ppv = nullptr;
  dd_obj* o = (dd_obj*)self;
  if (!o || !iid) return DDERR_INVALIDPARAM_;
  bool ok = iid_is_iunknown(iid);
  static const u8 k_gamma[8] = {0xAD,0x7A,0x00,0xC0,0x4F,0xC2,0x9B,0x4E};
  const bool want_gamma =
      guid_eq(iid, 0x69C11C3E, 0xB46B, 0x11D1, k_gamma);
  if (want_gamma && o->kind == 2 && o->is_primary) {
    // A fresh gamma-control object bound to this primary (retained);
    // the ramp itself lives on the primary so it survives the
    // control object's Release, like the DAC state it models.
    dd_obj* g = (dd_obj*)calloc(1, sizeof(dd_obj));
    if (!g) return DDERR_OUTOFMEMORY_;
    g->vtbl = g_ddgamma_vtbl;
    g->refcount = 1;
    g->kind = 5;
    dd_AR(o);
    g->gamma_surf = o;
    *ppv = g;
    return DD_OK_;
  }
  if (!ok && o->kind == 5) ok = want_gamma;
  else if (!ok && o->kind == 1) {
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
  if (o->kind == 5) {
    if (o->gamma_surf) dd_Rel(o->gamma_surf);
    free(o);
    return 0;
  }
  if (o->kind == 2) {
    // The live primary (and the DD singleton) live for the process:
    // refcount 0 keeps the object, AddRef revives it. A replaced
    // primary is no longer g_primary and frees normally below.
    if (o == g_primary) return 0;
    dd_dc_teardown(o);       // sync back + free an outstanding DC
    dd_overlay_detach(o);    // unregister + drop the overlay dest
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
  // DDSURFACEDESC/DESC2 parsed at the layout dwSize declares; an
  // unknown size is named, never read at guessed offsets.
  const u32* d = (const u32*)desc;
  desc_layout lay;
  if (!desc_layout_for(d[0], &lay)) return DDERR_INVALIDPARAM_;
  const u32 flags = d[1];
  const u32 h = d[2];
  const u32 w = d[3];
  const u32 caps0 = *(const u32*)((const u8*)desc + lay.caps_off);
  const int is_primary = (caps0 & DDSCAPS_PRIMARYSURFACE_) ? 1 : 0;
  const bool is_overlay = (caps0 & DDSCAPS_OVERLAY_) != 0;
  // An overlay is composited over a destination; it cannot BE the
  // primary. FOURCC/YUV overlay formats are rejected by the pixel-
  // format check below (DDERR_INVALIDPIXELFORMAT, no OVERLAYFOURCC).
  if (is_overlay && is_primary) return DDERR_INVALIDCAPS_;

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

  // Pixel format: DDPF_RGB flag + dwRGBBitCount at ddpf+8, masks at
  // ddpf+16..28. 8/16(555 or 565 by masks)/24/32 are real; anything
  // else (FOURCC, YUV, 15bpp...) is named DDERR_INVALIDPIXELFORMAT,
  // never silently widened to 32bpp.
  u32 bits = 32;  // default XRGB8888 for the primary
  u32 rmask = 0x00FF0000, gmask = 0x0000FF00, bmask = 0x000000FF, amask = 0;
  if (flags & 0x00001000u) {  // DDSD_PIXELFORMAT
    const u32* pfd = (const u32*)((const u8*)desc + lay.pf_off);
    if (pfd[1] & DDPF_PALETTEINDEXED8_) {
      bits = 8;  // palettized (indices, resolved via palette)
      rmask = gmask = bmask = amask = 0;
    } else if (pfd[1] & DDPF_RGB_) {
      bits = pfd[3];
      if (bits != 8 && bits != 16 && bits != 24 && bits != 32)
        return DDERR_INVALIDPIXELFORMAT_;
      if (bits == 8) {
        rmask = gmask = bmask = amask = 0;
      } else {
        rmask = pfd[4]; gmask = pfd[5]; bmask = pfd[6]; amask = pfd[7];
        if (!rmask && !gmask && !bmask) {
          // no masks given: the era defaults (565 for 16bpp)
          if (bits == 16) { rmask = 0xF800; gmask = 0x07E0; bmask = 0x001F; }
          else { rmask = 0x00FF0000; gmask = 0x0000FF00; bmask = 0x000000FF; }
        } else if (!rmask || !gmask || !bmask) {
          return DDERR_INVALIDPIXELFORMAT_;
        }
      }
    } else if (pfd[1] != 0) {
      return DDERR_INVALIDPIXELFORMAT_;  // FOURCC/YUV/alpha-only: named
    }
  }
  const u32 bpp = bits / 8;

  auto make_surface = [&](u32 caps, int primary) -> dd_obj* {
    dd_obj* s = (dd_obj*)calloc(1, sizeof(dd_obj));
    if (!s) return nullptr;
    s->vtbl = g_dds7_vtbl;
    s->refcount = 1;
    s->kind = 2;
    s->w = w ? w : g_disp_w;
    s->h = h ? h : g_disp_h;
    s->bpp = bpp;
    s->bits = bits;
    s->rmask = rmask; s->gmask = gmask; s->bmask = bmask; s->amask = amask;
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
        DDSCAPS_BACKBUFFER_ | DDSCAPS_FLIP_ | DDSCAPS_COMPLEX_ |
            (is_overlay ? DDSCAPS_OVERLAY_ : 0u),
        0);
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
    snprintf(line, sizeof(line), "ddraw: %s surface %ux%u %u-bpp",
             is_overlay ? "overlay" : "offscreen", s->w, s->h,
             s->bpp * 8);
    log_line(line);
  }
  *out_surf = (void**)s;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_DuplicateSurface(void*, void*, void**) {
  return E_NOTIMPL_DD;
}
int TRT_GUEST_ABI dd_EnumDisplayModes(void*, u32 flags, void* filter,
                                      void* ctx, void* cb) {
  // Real signature: (dwFlags, lpDDSurfaceDesc filter, lpContext,
  // lpEnumModesCallback). The callback is guest code: invoke it via
  // trt_call_guest with a desc in the filter's declared layout (136
  // DESC2 x64 when no filter is given). DDENUMRET_OK=1 continues,
  // DDENUMRET_CANCEL=0 stops. DDEDM_REFRESHRATES=1 asks for the
  // refresh rate to be filled (60 Hz scanout); without it refresh is
  // reported as 0, as real DirectDraw does.
  if (!cb) return DDERR_INVALIDPARAM_;
  desc_layout lay;
  u32 f_flags = 0, f_w = 0, f_h = 0, f_bits = 0, f_refresh = 0;
  if (filter) {
    const u32* f = (const u32*)filter;
    if (!desc_layout_for(f[0], &lay)) return DDERR_INVALIDPARAM_;
    f_flags = f[1];
    f_h = f[2];
    f_w = f[3];
    f_refresh = f[6];
    if (f_flags & 0x00001000u)  // DDSD_PIXELFORMAT
      f_bits = *(const u32*)((const u8*)filter + lay.pf_off + 12);
  } else {
    desc_layout_for(136, &lay);
  }
  static const u32 k_modes[][2] = {
      {640, 480}, {800, 600}, {1024, 768}, {1280, 720},
      {1280, 1024}, {1600, 900}, {1920, 1080},
  };
  const u32 refresh = (flags & 0x00000001u) ? 60 : 0;  // DDEDM_REFRESHRATES
  for (const auto& mode : k_modes) {
    for (u32 bits : {16u, 32u}) {
      if ((f_flags & 0x00000004u) && f_w != mode[0]) continue;   // WIDTH
      if ((f_flags & 0x00000002u) && f_h != mode[1]) continue;   // HEIGHT
      if ((f_flags & 0x00001000u) && f_bits && f_bits != bits) continue;
      if ((f_flags & 0x00040000u) && f_refresh && f_refresh != 60) continue;
      u8 buf[136];
      u32 pf[8];
      if (bits == 16)
        pf_words(16, 0xF800, 0x07E0, 0x001F, 0, pf);  // RGB565
      else
        pf_words(32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0, pf);
      desc_write(buf, lay,
                 0x00000001u | 0x00000002u | 0x00000004u | 0x00000008u |
                     0x00001000u | (refresh ? 0x00040000u : 0u),
                 mode[1], mode[0], mode[0] * (bits / 8), 0, refresh, nullptr,
                 DDSCAPS_PRIMARYSURFACE_, pf);
      const u64 cont =
          trt_call_guest(cb, (u64)(uintptr_t)buf, (u64)(uintptr_t)ctx, 0, 0);
      if ((u32)cont == 0) return DD_OK_;  // DDENUMRET_CANCEL
    }
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dd_EnumSurfaces(void*, u32, void*, void*, void*) {
  return DD_OK_;
}
int TRT_GUEST_ABI dd_FlipToGDISurface(void*) {
  // The GDI surface is the primary front store in this bridge (GetDC
  // syncs through it), so flipping to it is a no-op when a primary
  // exists and a named failure when none does -- never fake-OK.
  return g_primary ? DD_OK_ : DDERR_NOTFOUND_;
}
int TRT_GUEST_ABI dd_GetCaps(void*, void* caps, void* hel_caps) {
  // DDCAPS: dwSize at +0, dwCaps at +4, dwCaps2 at +8, dwPalCaps at
  // +24. Zero-fill the whole struct at the size the guest declared
  // (no guest garbage left in fields we do not claim), then set only
  // implemented bits. Truthful caps: BLT, BLTSTRETCH, PALETTE,
  // COLORKEY, BLTCOLORFILL, CANCLIP, CANBLTSYSMEM (slice 3) plus
  // GDI, OVERLAY, OVERLAYSTRETCH (slice 5, software composite; no
  // OVERLAYFOURCC -- YUV overlays are named at CreateSurface -- and
  // no OVERLAYCANTCLIP: the composite clips). dwCaps2 claims only
  // COLORCONTROLPRIMARY (gamma ramp on the primary); calibration,
  // color-control-overlay, autoflip and bob stay clear because they
  // are named-unsupported. dwCKeyCaps/dwFXCaps claim exactly the
  // blt+overlay colorkey/mirror/stretch the software paths do.
  // The HEL caps, when asked for, are honestly all-zero: there is no
  // separate emulation layer to claim capabilities for.
  auto fill = [](void* c, bool driver) -> bool {
    if (!c) return true;
    u32* p = (u32*)c;
    const u32 size = p[0];
    if (size < 8 || size > 4096) return false;
    memset(c, 0, size);
    p[0] = size;
    if (!driver) return true;
    p[1] = 0x9440CE40;  // dwCaps: BLT(0x40)|BLTSTRETCH(0x200)|
                        //        GDI(0x400)|OVERLAY(0x800)|
                        //        OVERLAYSTRETCH(0x4000)|PALETTE(0x8000)|
                        //        COLORKEY(0x400000)|
                        //        BLTCOLORFILL(0x4000000)|CANCLIP(0x10000000)|
                        //        CANBLTSYSMEM(0x80000000)
    const u32 words = size / 4;
    if (words > 2) p[2] = 0x00000080;  // dwCaps2: COLORCONTROLPRIMARY
    if (words > 3)
      p[3] = 0x00006633;  // dwCKeyCaps: DESTBLT|DESTBLTCLRSPACE|
                          // DESTOVERLAY|DESTOVERLAYCLRSPACE|SRCBLT|
                          // SRCBLTCLRSPACE|SRCOVERLAY|SRCOVERLAYCLRSPACE
    if (words > 4)
      p[4] = 0x000000C0u | 0x00001400u | 0x00014000u |  // dwFXCaps:
             0x00280000u | 0x02800000u | 0x18000000u;   // blt mirror/
      // shrink/stretch + overlay shrink/stretch/mirror (see header)
    if (words > 11) p[11] = 0x00000800;  // dwAlphaOverlayConstBitDepths: DDBD_8
    if (words > 17) p[17] = k_max_overlays;      // dwMaxVisibleOverlays
    if (words > 18) p[18] = dd_visible_overlays();  // dwCurrVisibleOverlays
    if (words > 33)
      p[33] = DDSCAPS_PRIMARYSURFACE_ | DDSCAPS_OVERLAY_ |
              DDSCAPS_OFFSCREENPLAIN_ | DDSCAPS_FLIP_ | DDSCAPS_COMPLEX_ |
              DDSCAPS_BACKBUFFER_ | DDSCAPS_PALETTE_ |
              DDSCAPS_SYSTEMMEMORY_;  // ddsCaps (system-memory surfaces)
    // Overlay stretch factors (x1000): the software composite scales
    // arbitrarily; claim a wide honest range. The field index moves
    // with the DDCAPS version the guest sized: DDSCAPS2 layouts
    // (>=328 bytes) put dwMinOverlayStretch at word 37, the DX3
    // layout (316) at word 34.
    if (size >= 328 && words > 38) { p[37] = 100; p[38] = 16000; }
    else if (size >= 316 && words > 35) { p[34] = 100; p[35] = 16000; }
    // dwPalCaps at +24: 8-bit palettes are real since slice 2, so
    // PALETTE above is no longer an overclaim.
    if (size >= 28)
      p[6] = DDPCAPS_8BIT_ | DDPCAPS_ALLOW256_ | DDPCAPS_PRIMARYSURFACE_;
    return true;
  };
  if (!fill(caps, true) || !fill(hel_caps, false))
    return DDERR_INVALIDPARAM_;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_GetDisplayMode(void*, void* out) {
  if (!out) return DDERR_INVALIDPARAM_;
  desc_layout lay;
  if (!desc_layout_for(*(const u32*)out, &lay)) return DDERR_INVALIDPARAM_;
  u32 pf[8];
  pf_words(32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0, pf);
  // CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT|REFRESHRATE; the display is
  // the 32bpp XRGB8888 scanout at 60 Hz SetDisplayMode records.
  desc_write(out, lay, 0x0004100F, g_disp_h, g_disp_w, g_disp_w * 4, 0, 60,
             nullptr, DDSCAPS_PRIMARYSURFACE_, pf);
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
  if (!out) return DDERR_INVALIDPARAM_;
  *out = 60;  // Hz, as documented (not millihertz)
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
int TRT_GUEST_ABI dd_GetAvailableVidMem(void*, void* caps, u32* total,
                                        u32* free_) {
  // Real DD4/7 signature: (LPDDSCAPS2, LPDWORD total, LPDWORD free).
  // There is no separate VRAM pool here -- surfaces are heap/system
  // memory -- so no invented megabytes: total is the surface bytes
  // actually accounted (primary + flip chain + registered surfaces,
  // each counted once) and free is 0 beyond that commitment. A pure
  // DDSCAPS_VIDEOMEMORY query honestly reports 0/0.
  if (!total || !free_) return DDERR_INVALIDPARAM_;
  const u32 want = caps ? *(const u32*)caps : 0;
  if ((want & 0x00004000u) && !(want & 0x00000800u)) {  // VIDEO, not SYSTEM
    *total = 0;
    *free_ = 0;
    return DD_OK_;
  }
  u64 used = 0;
  const dd_obj* seen[512];
  u32 n_seen = 0;
  auto account = [&](const dd_obj* head) {
    for (const dd_obj* s = head; s; s = s->attached) {
      bool dup = false;
      for (u32 i = 0; i < n_seen; ++i)
        if (seen[i] == s) { dup = true; break; }
      if (dup) continue;
      if (n_seen < 512) seen[n_seen++] = s;
      used += (u64)s->pitch * s->h;
    }
  };
  account(g_primary);
  for (u32 i = 0; i < k_max_surf; ++i)
    if (g_surf[i]) account(g_surf[i]);
  *total = used > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)used;
  *free_ = 0;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_GetSurfaceFromDC(void*, void* hdc, void** out) {
  if (!out) return DDERR_INVALIDPARAM_;
  *out = nullptr;
  if (!hdc) return DDERR_NOTFOUND_;
  auto scan = [&](dd_obj* head) -> dd_obj* {
    for (dd_obj* s = head; s; s = s->attached)
      if (s->dc_hdc == hdc) return s;
    return nullptr;
  };
  dd_obj* found = scan(g_primary);
  for (u32 i = 0; !found && i < k_max_surf; ++i)
    if (g_surf[i]) found = scan(g_surf[i]);
  if (!found) return DDERR_NOTFOUND_;
  dd_AR(found);
  *out = found;
  return DD_OK_;
}
int TRT_GUEST_ABI dd_RestoreAllSurfaces(void*) { return DD_OK_; }
int TRT_GUEST_ABI dd_TestCooperativeLevel(void*) { return DD_OK_; }
int TRT_GUEST_ABI dd_GetDeviceIdentifier(void*, void* out, u32) {
  // DDDEVICEIDENTIFIER2 (1068 bytes, NO dwSize): szDriver[512] at +0,
  // szDescription[512] at +512, liDriverVersion at +1024, dwVendorId
  // at +1032, dwDeviceId +1036, dwSubSysId +1040, dwRevision +1044,
  // guidDeviceIdentifier +1048, dwWHQLLevel +1064. Honest Tiramisu
  // identity with zero vendor/device ids -- never a fake NVIDIA id
  // (which also used to land inside szDriver).
  if (!out) return DDERR_INVALIDPARAM_;
  memset(out, 0, 1068);
  memcpy((u8*)out, "tiramisu_ddraw.dll", 19);
  memcpy((u8*)out + 512, "Tiramisu DirectDraw (Xbox)", 27);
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
int TRT_GUEST_ABI dds_AddOverlayDirtyRect(void* self, void* rect) {
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2 || !(d->caps & DDSCAPS_OVERLAY_))
    return DDERR_NOTAOVERLAYSURFACE_;
  if (rect) {
    const i32* r = (const i32*)rect;
    if (r[2] <= r[0] || r[3] <= r[1]) return DDERR_INVALIDPARAM_;
  }
  // The composite redraws the whole overlay at the next present, so
  // a dirty rect is recorded (and counted) but never narrows it.
  ++d->ov_dirty;
  return DD_OK_;
}
// ---- blt core (R16 slice 3) ----
// Raw pixel access + mask-based format conversion. Same-format blits
// copy raw bits (indices stay indices, exact 565 stays 565); cross-
// format blits go through ARGB8888. 8bpp decode uses the source
// surface's palette (gray index if none attached -- visible, no
// invented colors); 8bpp encode picks the nearest entry of the
// destination palette (luminance index if none).
static u32 dd_read_raw(const dd_obj* s, const u8* base, u32 x, u32 y) {
  const u8* px = base + (size_t)y * s->pitch + (size_t)x * s->bpp;
  u32 v = 0;
  for (u32 i = 0; i < s->bpp; ++i) v |= (u32)px[i] << (8 * i);
  return v;
}
static void dd_write_raw(dd_obj* s, u32 x, u32 y, u32 v) {
  u8* px = s->pixels + (size_t)y * s->pitch + (size_t)x * s->bpp;
  for (u32 i = 0; i < s->bpp; ++i) px[i] = (u8)(v >> (8 * i));
}
static u32 dd_mask_shift(u32 m) {
  u32 n = 0;
  while (m && !(m & 1)) { m >>= 1; ++n; }
  return n;
}
static u32 dd_chan_decode(u32 raw, u32 mask) {
  if (!mask) return 0;
  const u32 shift = dd_mask_shift(mask);
  const u32 maxv = mask >> shift;
  const u32 v = (raw & mask) >> shift;
  return maxv ? (u32)(((u64)v * 255 + maxv / 2) / maxv) : 0;
}
static u32 dd_chan_encode(u32 c8, u32 mask) {
  if (!mask) return 0;
  const u32 shift = dd_mask_shift(mask);
  const u32 maxv = mask >> shift;
  return (u32)(((u64)c8 * maxv + 127) / 255) << shift;
}
static u32 dd_decode_argb(const dd_obj* s, u32 raw, const dd_obj* pal) {
  if (s->bits == 8) {
    if (pal) {
      const u8* e = pal->pal_entries + (size_t)(raw & 0xFF) * 4;
      return 0xFF000000u | ((u32)e[0] << 16) | ((u32)e[1] << 8) | e[2];
    }
    const u32 v = raw & 0xFF;
    return 0xFF000000u | (v << 16) | (v << 8) | v;
  }
  const u32 a = s->amask ? dd_chan_decode(raw, s->amask) : 0xFF;
  return (a << 24) | (dd_chan_decode(raw, s->rmask) << 16) |
         (dd_chan_decode(raw, s->gmask) << 8) | dd_chan_decode(raw, s->bmask);
}
static u32 dd_encode_argb(const dd_obj* s, u32 argb) {
  if (s->bits == 8) {
    const u32 r = (argb >> 16) & 0xFF, g = (argb >> 8) & 0xFF, b = argb & 0xFF;
    if (!s->palette) return (r * 299 + g * 587 + b * 114) / 1000;
    u32 best = 0, best_d = 0xFFFFFFFFu;
    for (u32 i = 0; i < 256; ++i) {
      const u8* e = s->palette->pal_entries + (size_t)i * 4;
      const i32 dr = (i32)r - e[0], dg = (i32)g - e[1], db = (i32)b - e[2];
      const u32 d = (u32)(dr * dr + dg * dg + db * db);
      if (d < best_d) { best_d = d; best = i; if (!d) break; }
    }
    return best;
  }
  // 32bpp with no alpha mask is XRGB: the X byte is opaque 0xFF,
  // matching what guests write and what present uploads.
  const u32 alpha = s->amask ? dd_chan_encode((argb >> 24) & 0xFF, s->amask)
                             : (s->bits == 32 ? 0xFF000000u : 0u);
  return alpha |
         dd_chan_encode((argb >> 16) & 0xFF, s->rmask) |
         dd_chan_encode((argb >> 8) & 0xFF, s->gmask) |
         dd_chan_encode(argb & 0xFF, s->bmask);
}
static bool dd_same_format(const dd_obj* a, const dd_obj* b) {
  return a->bits == b->bits && a->rmask == b->rmask && a->gmask == b->gmask &&
         a->bmask == b->bmask && a->amask == b->amask;
}
// Clipper cliplist intersection: a destination with an attached
// clipper carrying an RGNDATA list only receives pixels inside one
// of its rects. A clipper with only an HWND (windowed) has no list
// here, so it clips nothing -- the window rect is not ours to invent.
static bool dd_clip_allows(const dd_obj* d, i64 x, i64 y) {
  const dd_obj* c = d->clipper;
  if (!c || !c->cliplist || c->cliplist_size < 32) return true;
  const u32* hdr = (const u32*)c->cliplist;
  u32 count = hdr[2];  // RGNDATAHEADER.nCount
  const u32 max_rects = (c->cliplist_size - 32) / 16;
  if (count > max_rects) count = max_rects;
  for (u32 i = 0; i < count; ++i) {
    const i32* r = (const i32*)(c->cliplist + 32 + (size_t)i * 16);
    if (x >= r[0] && y >= r[1] && x < r[2] && y < r[3]) return true;
  }
  return false;
}
struct dd_rect { i64 l, t, r, b; };
struct dd_blt_opts {
  bool key_src = false;
  u32 ks_lo = 0, ks_hi = 0;
  bool key_dest = false;
  u32 kd_lo = 0, kd_hi = 0;
  bool mirror_lr = false;
  bool mirror_ud = false;
};
static bool dd_key_hit(u32 raw, u32 lo, u32 hi) {
  if (lo > hi) { const u32 t = lo; lo = hi; hi = t; }
  return raw >= lo && raw <= hi;
}
// Nearest-neighbor stretch from sr into dr (both non-empty). Dst is
// clipped to the destination surface keeping the stretch mapping
// anchored to the original dst rect; src samples landing outside
// the source surface are skipped. Same-surface blits snapshot the
// source store first so overlapping scrolls do not smear.
static int dd_blt_core(dd_obj* d, dd_rect dr, dd_obj* s, dd_rect sr,
                       const dd_blt_opts& o) {
  const i64 dw = dr.r - dr.l, dh = dr.b - dr.t;
  const i64 sw = sr.r - sr.l, sh = sr.b - sr.t;
  if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return DDERR_INVALIDPARAM_;
  const bool clipped = d->clipper && d->clipper->cliplist;
  // Fast path: 1:1 same-format, no keys/mirror/clip, fully inside.
  if (!o.key_src && !o.key_dest && !o.mirror_lr && !o.mirror_ud && !clipped &&
      dd_same_format(d, s) && dw == sw && dh == sh && s != d &&
      dr.l >= 0 && dr.t >= 0 && dr.r <= d->w && dr.b <= d->h &&
      sr.l >= 0 && sr.t >= 0 && sr.r <= s->w && sr.b <= s->h) {
    for (i64 y = 0; y < dh; ++y)
      memcpy(d->pixels + (size_t)(dr.t + y) * d->pitch +
                 (size_t)dr.l * d->bpp,
             s->pixels + (size_t)(sr.t + y) * s->pitch +
                 (size_t)sr.l * s->bpp,
             (size_t)dw * d->bpp);
    return DD_OK_;
  }
  u8* snap = nullptr;
  const u8* sbase = s->pixels;
  if (s == d) {
    snap = (u8*)malloc((size_t)s->pitch * s->h);
    if (!snap) return DDERR_OUTOFMEMORY_;
    memcpy(snap, s->pixels, (size_t)s->pitch * s->h);
    sbase = snap;
  }
  const bool same_fmt = dd_same_format(d, s);
  const i64 x0 = dr.l < 0 ? 0 : dr.l, x1 = dr.r > d->w ? d->w : dr.r;
  const i64 y0 = dr.t < 0 ? 0 : dr.t, y1 = dr.b > d->h ? d->h : dr.b;
  for (i64 y = y0; y < y1; ++y) {
    const i64 v = o.mirror_ud ? (dr.b - 1 - y) : (y - dr.t);
    const i64 sy = sr.t + v * sh / dh;
    if (sy < 0 || sy >= s->h) continue;
    for (i64 x = x0; x < x1; ++x) {
      if (!dd_clip_allows(d, x, y)) continue;
      const i64 u = o.mirror_lr ? (dr.r - 1 - x) : (x - dr.l);
      const i64 sx = sr.l + u * sw / dw;
      if (sx < 0 || sx >= s->w) continue;
      const u32 raw = dd_read_raw(s, sbase, (u32)sx, (u32)sy);
      if (o.key_src && dd_key_hit(raw, o.ks_lo, o.ks_hi)) continue;
      if (o.key_dest &&
          !dd_key_hit(dd_read_raw(d, d->pixels, (u32)x, (u32)y), o.kd_lo,
                      o.kd_hi))
        continue;
      dd_write_raw(d, (u32)x, (u32)y,
                   same_fmt ? raw
                            : dd_encode_argb(
                                  d, dd_decode_argb(s, raw, s->palette)));
    }
  }
  free(snap);
  return DD_OK_;
}
// DDBLTFX layout depends on the guest ABI, told apart by dwSize:
// x64 sizeof=128 (dwFillColor +104, ddckDestColorkey +112,
// ddckSrcColorkey +120), x86 sizeof=100 (+80/+84/+92). dwDDFX is +4
// and dwROP +8 on both. dwSize 0 is treated as the x64 guest layout;
// any other size is invalid when fx fields are actually needed.
struct dd_fx {
  u32 ddfx = 0, rop = 0, fill = 0;
  u32 dck_lo = 0, dck_hi = 0, sck_lo = 0, sck_hi = 0;
};
static bool dd_parse_fx(const void* fx, dd_fx* out) {
  if (!fx) return false;
  const u8* f = (const u8*)fx;
  const u32 size = *(const u32*)f;
  u32 fill_off, dck_off, sck_off;
  if (size == 0 || size >= 128) {
    fill_off = 104; dck_off = 112; sck_off = 120;
  } else if (size == 100) {
    fill_off = 80; dck_off = 84; sck_off = 92;
  } else {
    return false;
  }
  out->ddfx = *(const u32*)(f + 4);
  out->rop = *(const u32*)(f + 8);
  out->fill = *(const u32*)(f + fill_off);
  out->dck_lo = *(const u32*)(f + dck_off);
  out->dck_hi = *(const u32*)(f + dck_off + 4);
  out->sck_lo = *(const u32*)(f + sck_off);
  out->sck_hi = *(const u32*)(f + sck_off + 4);
  return true;
}
static bool dd_rect_arg(const void* rect, u32 w, u32 h, dd_rect* out) {
  if (!rect) {
    *out = {0, 0, (i64)w, (i64)h};
    return true;
  }
  const i32* r = (const i32*)rect;  // RECT left,top,right,bottom
  *out = {r[0], r[1], r[2], r[3]};
  return out->r > out->l && out->b > out->t;
}

int TRT_GUEST_ABI dds_Blt(void* self, void* dst_rect, void* src_obj,
                          void* src_rect, u32 flags, void* fx) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* s = (dd_obj*)src_obj;
  if (!d || d->kind != 2 || !d->pixels) return DDERR_INVALIDPARAM_;
  if (d->dc_hdc || (s && s->kind == 2 && s->dc_hdc))
    return DDERR_WASSTILLDRAWING_;  // a DC is out on src or dst
  if (flags & DDBLT_UNSUPPORTED_) return DDERR_UNSUPPORTED_;
  if (flags & ~DDBLT_KNOWN_) return DDERR_UNSUPPORTED_;
  dd_rect dr;
  if (!dd_rect_arg(dst_rect, d->w, d->h, &dr)) return DDERR_INVALIDPARAM_;
  dd_fx f;
  const bool fx_needed = flags & (DDBLT_COLORFILL_ | DDBLT_DDFX_ | DDBLT_ROP_ |
                                  DDBLT_KEYDESTOVERRIDE_ |
                                  DDBLT_KEYSRCOVERRIDE_);
  if (fx_needed && !dd_parse_fx(fx, &f)) return DDERR_INVALIDPARAM_;
  if ((flags & DDBLT_ROP_) && f.rop != SRCCOPY_ROP_)
    return DDERR_UNSUPPORTED_;  // only SRCCOPY is real
  dd_blt_opts o;
  if (flags & DDBLT_DDFX_) {
    if (f.ddfx & DDBLTFX_UNSUPPORTED_) return DDERR_UNSUPPORTED_;
    // ARITHSTRETCHY/NOTEARING are quality hints; nearest stretch with
    // no tearing concept satisfies them honestly enough to accept.
    o.mirror_lr = (f.ddfx & DDBLTFX_MIRRORLEFTRIGHT_) != 0;
    o.mirror_ud = (f.ddfx & DDBLTFX_MIRRORUPDOWN_) != 0;
  }
  if (flags & DDBLT_KEYDESTOVERRIDE_) {
    o.key_dest = true; o.kd_lo = f.dck_lo; o.kd_hi = f.dck_hi;
  } else if (flags & DDBLT_KEYDEST_) {
    if (!d->ck_dst_set) return DDERR_COLORKEYNOTSET_;
    o.key_dest = true; o.kd_lo = d->ck_dst_lo; o.kd_hi = d->ck_dst_hi;
  }
  if (flags & DDBLT_COLORFILL_) {
    // dwFillColor is a raw pixel in the destination format. With
    // KEYDEST, only destination pixels matching the key are filled.
    const i64 x0 = dr.l < 0 ? 0 : dr.l, x1 = dr.r > d->w ? d->w : dr.r;
    const i64 y0 = dr.t < 0 ? 0 : dr.t, y1 = dr.b > d->h ? d->h : dr.b;
    for (i64 y = y0; y < y1; ++y)
      for (i64 x = x0; x < x1; ++x) {
        if (!dd_clip_allows(d, x, y)) continue;
        if (o.key_dest &&
            !dd_key_hit(dd_read_raw(d, d->pixels, (u32)x, (u32)y), o.kd_lo,
                        o.kd_hi))
          continue;
        dd_write_raw(d, (u32)x, (u32)y, f.fill);
      }
    return DD_OK_;
  }
  if (!s || s->kind != 2 || !s->pixels) return DDERR_INVALIDPARAM_;
  if (flags & DDBLT_KEYSRCOVERRIDE_) {
    o.key_src = true; o.ks_lo = f.sck_lo; o.ks_hi = f.sck_hi;
  } else if (flags & DDBLT_KEYSRC_) {
    if (!s->ck_src_set) return DDERR_COLORKEYNOTSET_;
    o.key_src = true; o.ks_lo = s->ck_src_lo; o.ks_hi = s->ck_src_hi;
  }
  dd_rect sr;
  if (!dd_rect_arg(src_rect, s->w, s->h, &sr)) return DDERR_INVALIDPARAM_;
  return dd_blt_core(d, dr, s, sr, o);
}
int TRT_GUEST_ABI dds_BltBatch(void*, void*, u32, u32, void*) {
  return E_NOTIMPL_DD;
}
int TRT_GUEST_ABI dds_BltFast(void* self, u32 dx_u, u32 dy_u, void* src_obj,
                              void* src_rect, u32 flags) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* s = (dd_obj*)src_obj;
  if (!d || d->kind != 2 || !d->pixels || !s || s->kind != 2 || !s->pixels)
    return DDERR_INVALIDPARAM_;
  if (d->dc_hdc || s->dc_hdc) return DDERR_WASSTILLDRAWING_;
  const u32 known = DDBLTFAST_SRCCOLORKEY_ | DDBLTFAST_DESTCOLORKEY_ |
                    DDBLTFAST_NOCOLORKEY_ | DDBLTFAST_WAIT_ |
                    DDBLTFAST_DONOTWAIT_;
  if (flags & ~known) return DDERR_UNSUPPORTED_;
  dd_blt_opts o;
  if (flags & DDBLTFAST_SRCCOLORKEY_) {
    if (!s->ck_src_set) return DDERR_COLORKEYNOTSET_;
    o.key_src = true; o.ks_lo = s->ck_src_lo; o.ks_hi = s->ck_src_hi;
  }
  if (flags & DDBLTFAST_DESTCOLORKEY_) {
    if (!d->ck_dst_set) return DDERR_COLORKEYNOTSET_;
    o.key_dest = true; o.kd_lo = d->ck_dst_lo; o.kd_hi = d->ck_dst_hi;
  }
  dd_rect sr;
  if (!dd_rect_arg(src_rect, s->w, s->h, &sr)) return DDERR_INVALIDPARAM_;
  // dx/dy are DWORDs in the signature but titles pass negative
  // coordinates for partially-offscreen sprites; reinterpret signed
  // and clip (the old u32 math underflowed into a huge memcpy).
  const i64 dx = (i32)dx_u, dy = (i32)dy_u;
  const dd_rect dr = {dx, dy, dx + (sr.r - sr.l), dy + (sr.b - sr.t)};
  return dd_blt_core(d, dr, s, sr, o);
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
int TRT_GUEST_ABI dds_EnumOverlayZOrders(void* self, u32 flags, void* ctx,
                                         void* cb) {
  // Real signature: (dwFlags, lpContext, lpEnumSurfacesCallback);
  // the callback receives (surface, desc, context) and returns
  // DDENUMRET_OK=1 to continue / DDENUMRET_CANCEL=0 to stop.
  // DDENUMOVERLAYZ_BACKTOFRONT=0, FRONTTOBACK=1. Only overlays
  // whose destination is this surface are enumerated.
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2 || !cb || flags > 1) return DDERR_INVALIDPARAM_;
  for (u32 n = 0; n < g_overlay_count; ++n) {
    dd_obj* ov = g_overlays[flags == 1 ? (g_overlay_count - 1 - n) : n];
    if (ov->ov_dest != d) continue;
    u8 buf[136];
    desc_layout lay;
    desc_layout_for(136, &lay);
    u32 pf[8];
    pf_words(ov->bits, ov->rmask, ov->gmask, ov->bmask, ov->amask, pf);
    desc_write(buf, lay, 0x0000100F, ov->h, ov->w, ov->pitch, 0, 0,
               nullptr, ov->caps, pf);
    const u64 cont = trt_call_guest(cb, (u64)(uintptr_t)ov,
                                    (u64)(uintptr_t)buf,
                                    (u64)(uintptr_t)ctx, 0);
    if ((u32)cont == 0) return DD_OK_;  // DDENUMRET_CANCEL
  }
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
    for (u32 x = 0; x < src->w; ++x)
      dst_row[x] = dd_decode_argb(
                       src, dd_read_raw(src, src->pixels, x, y), pal) |
                   0xFF000000u;
  }
  // Software overlay composite (slice 5), back-to-front, into the
  // upload only -- the primary store itself is never written, like
  // hardware scanout. Dest colorkey tests the displayed front
  // store's raw pixel; src colorkey tests the overlay's raw pixel.
  for (u32 oi = 0; oi < g_overlay_count; ++oi) {
    dd_obj* ov = g_overlays[oi];
    if (!ov->ov_visible || !ov->pixels || !ov->ov_dest) continue;
    if (ov->ov_dest != src && !ov->ov_dest->is_primary) continue;
    const i64 dw = (i64)ov->ov_dst[2] - ov->ov_dst[0];
    const i64 dh = (i64)ov->ov_dst[3] - ov->ov_dst[1];
    const i64 sw = (i64)ov->ov_src[2] - ov->ov_src[0];
    const i64 sh = (i64)ov->ov_src[3] - ov->ov_src[1];
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) continue;
    const i64 x0 = ov->ov_dst[0] < 0 ? 0 : ov->ov_dst[0];
    const i64 y0 = ov->ov_dst[1] < 0 ? 0 : ov->ov_dst[1];
    const i64 x1 = ov->ov_dst[2] > (i32)src->w ? src->w : ov->ov_dst[2];
    const i64 y1 = ov->ov_dst[3] > (i32)src->h ? src->h : ov->ov_dst[3];
    for (i64 y = y0; y < y1; ++y) {
      const i64 v = ov->ov_mirror_ud ? (ov->ov_dst[3] - 1 - y)
                                     : (y - ov->ov_dst[1]);
      const i64 sy = ov->ov_src[1] + v * sh / dh;
      if (sy < 0 || sy >= ov->h) continue;
      u32* dst_row = (u32*)bits + (size_t)y * src->w;
      for (i64 x = x0; x < x1; ++x) {
        const i64 u = ov->ov_mirror_lr ? (ov->ov_dst[2] - 1 - x)
                                       : (x - ov->ov_dst[0]);
        const i64 sx = ov->ov_src[0] + u * sw / dw;
        if (sx < 0 || sx >= ov->w) continue;
        const u32 raw = dd_read_raw(ov, ov->pixels, (u32)sx, (u32)sy);
        if (ov->ov_ks_set && dd_key_hit(raw, ov->ov_ks_lo, ov->ov_ks_hi))
          continue;
        if (ov->ov_kd_set &&
            !dd_key_hit(dd_read_raw(src, src->pixels, (u32)x, (u32)y),
                        ov->ov_kd_lo, ov->ov_kd_hi))
          continue;
        const u32 argb =
            dd_decode_argb(ov, raw, ov->palette) | 0xFF000000u;
        if (ov->ov_alpha >= 255) {
          dst_row[x] = argb;
        } else if (ov->ov_alpha > 0) {
          const u32 a = ov->ov_alpha, ia = 255 - a;
          const u32 dst = dst_row[x];
          const u32 r = (((argb >> 16) & 0xFF) * a +
                         ((dst >> 16) & 0xFF) * ia) / 255;
          const u32 g = (((argb >> 8) & 0xFF) * a +
                         ((dst >> 8) & 0xFF) * ia) / 255;
          const u32 b = ((argb & 0xFF) * a + (dst & 0xFF) * ia) / 255;
          dst_row[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
      }
    }
    ov->ov_dirty = 0;
  }
  // Gamma (slice 5): the primary's ramp, applied last like the DAC.
  {
    dd_obj* gs = (g_primary && g_primary->gamma_set) ? g_primary
                 : (src->gamma_set ? src : nullptr);
    if (gs) {
      u32* px = (u32*)bits;
      for (size_t i = 0; i < (size_t)src->w * src->h; ++i) {
        const u32 v = px[i];
        px[i] = 0xFF000000u |
                ((u32)(gs->gamma[((v >> 16) & 0xFF)] >> 8) << 16) |
                ((u32)(gs->gamma[256 + ((v >> 8) & 0xFF)] >> 8) << 8) |
                (u32)(gs->gamma[512 + (v & 0xFF)] >> 8);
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
    if (members[i]->locked || members[i]->dc_hdc)
      return DDERR_WASSTILLDRAWING_;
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
  p[1] = p[2] = p[3] = 0;  // DDSCAPS2 caps2/3/4: nothing claimed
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
int TRT_GUEST_ABI dds_GetColorKey(void* self, u32 flags, void* out) {
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2 || !out) return DDERR_INVALIDPARAM_;
  u32* ck = (u32*)out;  // DDCOLORKEY { dwColorSpaceLowValue, HighValue }
  if (flags & (DDCKEY_SRCBLT_ | DDCKEY_SRCOVERLAY_)) {
    if (!d->ck_src_set) return DDERR_COLORKEYNOTSET_;
    ck[0] = d->ck_src_lo; ck[1] = d->ck_src_hi;
    return DD_OK_;
  }
  if (flags & (DDCKEY_DESTBLT_ | DDCKEY_DESTOVERLAY_)) {
    if (!d->ck_dst_set) return DDERR_COLORKEYNOTSET_;
    ck[0] = d->ck_dst_lo; ck[1] = d->ck_dst_hi;
    return DD_OK_;
  }
  return DDERR_INVALIDPARAM_;
}
namespace {
// Sync the DC raster back into the surface store (format-encoded).
bool dd_dc_sync_back(dd_obj* s) {
  if (!s || !s->dc_hdc || !s->pixels) return false;
  const size_t n = (size_t)s->w * s->h;
  u32* argb = (u32*)malloc(n * 4);
  if (!argb) return false;
  bool ok = trt_raster::export_argb(s->dc_hdc, (i32)s->w, (i32)s->h, argb);
  if (ok) {
    for (u32 y = 0; y < s->h; ++y)
      for (u32 x = 0; x < s->w; ++x)
        dd_write_raw(s, x, y,
                     dd_encode_argb(s, argb[(size_t)y * s->w + x]));
  }
  free(argb);
  return ok;
}
void dd_dc_teardown(dd_obj* s) {
  if (!s || !s->dc_hdc) return;
  dd_dc_sync_back(s);  // best effort: release must not strand the DC
  trt_gdi_forget_dc(s->dc_hdc);
  trt_user32_dc_release(s->dc_hdc);
  s->dc_hdc = nullptr;
}
void dd_overlay_detach(dd_obj* s) {
  if (!s) return;
  for (u32 i = 0; i < g_overlay_count; ++i) {
    if (g_overlays[i] != s) continue;
    for (u32 j = i + 1; j < g_overlay_count; ++j)
      g_overlays[j - 1] = g_overlays[j];
    --g_overlay_count;
    break;
  }
  s->ov_visible = 0;
  if (s->ov_dest) {
    dd_obj* dest = s->ov_dest;
    s->ov_dest = nullptr;
    dd_Rel(dest);
  }
}
// Overlay/gamma changes are visible immediately on real hardware
// (scanout), so attempt a real present of the front store. With no
// host backend present_store fails named and counts nothing; the
// stored state then applies at the next Flip/Unlock. The result is
// deliberately not propagated: the state change itself succeeded.
void dd_try_present_front() {
  if (g_primary) (void)present_store(g_primary, g_primary->palette);
}
}  // namespace
int TRT_GUEST_ABI dds_GetDC(void* self, void* hdc_out) {
  dd_obj* d = (dd_obj*)self;
  if (!hdc_out) return DDERR_INVALIDPARAM_;
  *(void**)hdc_out = nullptr;
  if (!d || d->kind != 2 || !d->pixels) return DDERR_INVALIDPARAM_;
  if (d->dc_hdc) return DDERR_DCALREADYCREATED_;
  if (d->locked) return DDERR_WASSTILLDRAWING_;
  void* hdc = trt_user32_dc_alloc();
  if (!hdc) return DDERR_NODC_;
  trt_gdi_surface_hint(hdc, (i32)d->w, (i32)d->h);
  const size_t n = (size_t)d->w * d->h;
  u32* argb = (u32*)malloc(n * 4);
  bool ok = argb != nullptr;
  if (ok) {
    for (u32 y = 0; y < d->h; ++y)
      for (u32 x = 0; x < d->w; ++x)
        argb[(size_t)y * d->w + x] =
            dd_decode_argb(d, dd_read_raw(d, d->pixels, x, y), d->palette) |
            0xFF000000u;
    ok = trt_raster::import_argb(hdc, (i32)d->w, (i32)d->h, argb);
  }
  free(argb);
  if (!ok) {
    trt_gdi_forget_dc(hdc);
    trt_user32_dc_release(hdc);
    log_line("ddraw: GetDC raster sync-in failed (DDERR_NODC)");
    return DDERR_NODC_;
  }
  d->dc_hdc = hdc;
  *(void**)hdc_out = hdc;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_GetFlipStatus(void*, u32) { return DD_OK_; }
int TRT_GUEST_ABI dds_GetOverlayPosition(void* self, i32* x, i32* y) {
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2 || !(d->caps & DDSCAPS_OVERLAY_))
    return DDERR_NOTAOVERLAYSURFACE_;
  if (!x || !y) return DDERR_INVALIDPARAM_;
  if (!d->ov_dest) return DDERR_NOOVERLAYDEST_;
  *x = d->ov_dst[0];
  *y = d->ov_dst[1];
  return DD_OK_;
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
// palettized (DDPF_PALETTEINDEXED8, no RGB masks); 16bpp reports the
// masks it was created with (555 vs 565), 24/32 theirs.
void write_pixel_format(u32* pfd, const dd_obj* d) {
  const u32 bits = d ? d->bits : 32;
  pfd[0] = 32;  // dwSize
  pfd[2] = 0;   // FOURCC
  pfd[3] = bits;
  if (bits == 8) {
    pfd[1] = DDPF_PALETTEINDEXED8_;
    pfd[4] = pfd[5] = pfd[6] = pfd[7] = 0;
  } else {
    pfd[1] = DDPF_RGB_ | ((d && d->amask) ? 0x00000001u : 0u);  // ALPHAPIXELS
    pfd[4] = d ? d->rmask : 0x00FF0000;
    pfd[5] = d ? d->gmask : 0x0000FF00;
    pfd[6] = d ? d->bmask : 0x000000FF;
    pfd[7] = d ? d->amask : 0;
  }
}
}  // namespace
int TRT_GUEST_ABI dds_GetPixelFormat(void* self, void* out) {
  dd_obj* d = (dd_obj*)self;
  if (!out) return DDERR_INVALIDPARAM_;
  write_pixel_format((u32*)out, d);
  return DD_OK_;
}
int TRT_GUEST_ABI dds_GetSurfaceDesc(void* self, void* out) {
  dd_obj* d = (dd_obj*)self;
  if (!out || !d) return DDERR_INVALIDPARAM_;
  desc_layout lay;
  if (!desc_layout_for(*(const u32*)out, &lay)) return DDERR_INVALIDPARAM_;
  u32 backs = 0;
  for (dd_obj* cur = d->attached; cur; cur = cur->attached) ++backs;
  u32 pf[8];
  pf_words(d->bits, d->rmask, d->gmask, d->bmask, d->amask, pf);
  // CAPS|HEIGHT|WIDTH|PITCH|BACKBUFFERCOUNT|PIXELFORMAT, zero-filled
  // at the guest's declared layout (lpSurface stays null: Lock is
  // the call that hands out the pixel pointer).
  desc_write(out, lay, 0x0000102F, d->h, d->w, d->pitch, backs, 0, nullptr,
             d->caps, pf);
  return DD_OK_;
}
int TRT_GUEST_ABI dds_Initialize(void*, const void*, void*, u32) {
  return DDERR_ALREADYINITIALIZED_;
}
int TRT_GUEST_ABI dds_IsLost(void*) { return DD_OK_; }  // never lost
int TRT_GUEST_ABI dds_Lock(void* self, void*, void* desc_out, u32, void*) {
  dd_obj* d = (dd_obj*)self;
  if (!d || !d->pixels || !desc_out) return DDERR_INVALIDPARAM_;
  desc_layout lay;
  // Validate the desc layout before taking the lock: a bad dwSize is
  // named and leaves the surface unlocked, not half-locked.
  if (!desc_layout_for(*(const u32*)desc_out, &lay))
    return DDERR_INVALIDPARAM_;
  if (d->locked || d->dc_hdc) return DDERR_WASSTILLDRAWING_;
  d->locked = 1;
  u32 backs = 0;
  for (dd_obj* cur = d->attached; cur; cur = cur->attached) ++backs;
  u32 pf[8];
  pf_words(d->bits, d->rmask, d->gmask, d->bmask, d->amask, pf);
  // CAPS|HEIGHT|WIDTH|PITCH|BACKBUFFERCOUNT|LPSURFACE|PIXELFORMAT;
  // lpSurface lands at the layout's offset (v1 guests included).
  desc_write(desc_out, lay, 0x0000182F, d->h, d->w, d->pitch, backs, 0,
             d->pixels, d->caps, pf);
  return DD_OK_;
}
int TRT_GUEST_ABI dds_ReleaseDC(void* self, void* hdc) {
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2 || !hdc || d->dc_hdc != hdc) return DDERR_NODC_;
  const bool ok = dd_dc_sync_back(d);
  trt_gdi_forget_dc(hdc);
  trt_user32_dc_release(hdc);
  d->dc_hdc = nullptr;
  if (!ok) {
    log_line("ddraw: ReleaseDC raster sync-out failed (DDERR_NODC)");
    return DDERR_NODC_;
  }
  return DD_OK_;
}
int TRT_GUEST_ABI dds_Restore(void*) { return DD_OK_; }
int TRT_GUEST_ABI dds_SetClipper(void* self, void* clip) {
  dd_obj* o = (dd_obj*)self;
  if (clip) dd_AR(clip);
  if (o->clipper) dd_Rel(o->clipper);
  o->clipper = (dd_obj*)clip;
  return DD_OK_;
}
int TRT_GUEST_ABI dds_SetColorKey(void* self, u32 flags, void* ck_arg) {
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2 || !ck_arg) return DDERR_INVALIDPARAM_;
  const u32 known = DDCKEY_COLORSPACE_ | DDCKEY_DESTBLT_ |
                    DDCKEY_DESTOVERLAY_ | DDCKEY_SRCBLT_ | DDCKEY_SRCOVERLAY_;
  if (flags & ~known) return DDERR_INVALIDPARAM_;
  const u32* ck = (const u32*)ck_arg;
  bool any = false;
  if (flags & (DDCKEY_SRCBLT_ | DDCKEY_SRCOVERLAY_)) {
    d->ck_src_lo = ck[0]; d->ck_src_hi = ck[1]; d->ck_src_set = 1;
    any = true;
  }
  if (flags & (DDCKEY_DESTBLT_ | DDCKEY_DESTOVERLAY_)) {
    d->ck_dst_lo = ck[0]; d->ck_dst_hi = ck[1]; d->ck_dst_set = 1;
    any = true;
  }
  return any ? DD_OK_ : DDERR_INVALIDPARAM_;
}
int TRT_GUEST_ABI dds_SetOverlayPosition(void* self, i32 x, i32 y) {
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2 || !(d->caps & DDSCAPS_OVERLAY_))
    return DDERR_NOTAOVERLAYSURFACE_;
  if (!d->ov_dest) return DDERR_NOOVERLAYDEST_;
  const i32 w = d->ov_dst[2] - d->ov_dst[0];
  const i32 h = d->ov_dst[3] - d->ov_dst[1];
  d->ov_dst[0] = x;
  d->ov_dst[1] = y;
  d->ov_dst[2] = x + w;
  d->ov_dst[3] = y + h;
  if (d->ov_visible) dd_try_present_front();
  return DD_OK_;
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
  if (d->dc_hdc && !d->locked) return DDERR_WASSTILLDRAWING_;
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
namespace {
// DDOVERLAYFX layout by dwSize: x86 sizeof=64 (alphaSrcConst +32,
// dckDest +40, dckSrc +48, dwDDFX +56), x64 sizeof=80 (the two
// surface-pointer unions widen: alphaSrcConst +36, dckDest +56,
// dckSrc +64, dwDDFX +72). dwSize 0 is the x64 guest layout.
struct dd_ovfx {
  u32 alpha_src = 255;
  u32 dck_lo = 0, dck_hi = 0, sck_lo = 0, sck_hi = 0;
  u32 ddfx = 0;
};
bool dd_parse_ovfx(const void* fx, dd_ovfx* out) {
  if (!fx) return false;
  const u8* f = (const u8*)fx;
  const u32 size = *(const u32*)f;
  u32 a_depth_off, a_off, dck_off, sck_off, ddfx_off;
  if (size == 0 || size >= 80) {
    a_depth_off = 32; a_off = 36; dck_off = 56; sck_off = 64; ddfx_off = 72;
  } else if (size == 64) {
    a_depth_off = 28; a_off = 32; dck_off = 40; sck_off = 48; ddfx_off = 56;
  } else {
    return false;
  }
  const u32 depth = *(const u32*)(f + a_depth_off);
  const u32 raw_alpha = *(const u32*)(f + a_off);
  if (depth == 0 || depth == 8) {
    out->alpha_src = raw_alpha > 255 ? 255 : raw_alpha;
  } else if (depth == 1 || depth == 2 || depth == 4) {
    const u32 maxv = (1u << depth) - 1;
    out->alpha_src = (raw_alpha > maxv ? maxv : raw_alpha) * 255 / maxv;
  } else {
    return false;
  }
  out->dck_lo = *(const u32*)(f + dck_off);
  out->dck_hi = *(const u32*)(f + dck_off + 4);
  out->sck_lo = *(const u32*)(f + sck_off);
  out->sck_hi = *(const u32*)(f + sck_off + 4);
  out->ddfx = *(const u32*)(f + ddfx_off);
  return true;
}
}  // namespace
int TRT_GUEST_ABI dds_UpdateOverlay(void* self, void* src_rect,
                                    void* dest_obj, void* dst_rect,
                                    u32 flags, void* fx) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* dest = (dd_obj*)dest_obj;
  if (!d || d->kind != 2 || !(d->caps & DDSCAPS_OVERLAY_))
    return DDERR_NOTAOVERLAYSURFACE_;
  if (flags & ~DDOVER_KNOWN_) return DDERR_UNSUPPORTED_;
  if (flags & DDOVER_UNSUPPORTED_) {
    log_line("ddraw: UpdateOverlay alpha/bob/autoflip flag named "
             "DDERR_UNSUPPORTED, state unchanged");
    return DDERR_UNSUPPORTED_;
  }
  if ((flags & DDOVER_SHOW_) && (flags & DDOVER_HIDE_))
    return DDERR_INVALIDPARAM_;
  if (!dest) {
    if (!(flags & DDOVER_HIDE_)) return DDERR_NOOVERLAYDEST_;
    if (!d->ov_dest) return DDERR_NOOVERLAYDEST_;
    d->ov_visible = 0;
    dd_try_present_front();
    return DD_OK_;
  }
  if (dest->kind != 2 || dest == d) return DDERR_INVALIDPARAM_;
  dd_rect sr, dr;
  if (!dd_rect_arg(src_rect, d->w, d->h, &sr) ||
      !dd_rect_arg(dst_rect, dest->w, dest->h, &dr))
    return DDERR_INVALIDPARAM_;
  if (sr.r <= 0 || sr.b <= 0 || sr.l >= d->w || sr.t >= d->h)
    return DDERR_INVALIDPARAM_;  // src rect misses the overlay entirely
  dd_ovfx f;
  const bool fx_needed = flags & (DDOVER_ALPHASRCCONSTOVERRIDE_ |
                                  DDOVER_KEYDESTOVERRIDE_ |
                                  DDOVER_KEYSRCOVERRIDE_ | DDOVER_DDFX_);
  if (fx_needed && !dd_parse_ovfx(fx, &f)) return DDERR_INVALIDPARAM_;
  u32 ks_lo = 0, ks_hi = 0, kd_lo = 0, kd_hi = 0;
  bool ks_set = false, kd_set = false;
  if (flags & DDOVER_KEYSRCOVERRIDE_) {
    ks_set = true; ks_lo = f.sck_lo; ks_hi = f.sck_hi;
  } else if (flags & DDOVER_KEYSRC_) {
    if (!d->ck_src_set) return DDERR_COLORKEYNOTSET_;
    ks_set = true; ks_lo = d->ck_src_lo; ks_hi = d->ck_src_hi;
  }
  if (flags & DDOVER_KEYDESTOVERRIDE_) {
    kd_set = true; kd_lo = f.dck_lo; kd_hi = f.dck_hi;
  } else if (flags & DDOVER_KEYDEST_) {
    if (!dest->ck_dst_set) return DDERR_COLORKEYNOTSET_;
    kd_set = true; kd_lo = dest->ck_dst_lo; kd_hi = dest->ck_dst_hi;
  }
  bool mirror_lr = (flags & DDOVER_MIRRORLEFTRIGHT_) != 0;
  bool mirror_ud = (flags & DDOVER_MIRRORUPDOWN_) != 0;
  if (flags & DDOVER_DDFX_) {
    // DDOVERFX: ARITHSTRETCHY=1 (nearest satisfies), MIRRORLR=2, UD=4.
    if (f.ddfx & ~0x7u) return DDERR_UNSUPPORTED_;
    mirror_lr = mirror_lr || (f.ddfx & 0x2u);
    mirror_ud = mirror_ud || (f.ddfx & 0x4u);
  }
  bool registered = false;
  for (u32 i = 0; i < g_overlay_count; ++i)
    if (g_overlays[i] == d) registered = true;
  if (!registered && g_overlay_count >= k_max_overlays) {
    log_line("ddraw: UpdateOverlay overlay table full (DDERR_OUTOFMEMORY)");
    return DDERR_OUTOFMEMORY_;
  }
  // All validation passed; commit state.
  if (d->ov_dest != dest) {
    dd_AR(dest);
    if (d->ov_dest) dd_Rel(d->ov_dest);
    d->ov_dest = dest;
  }
  d->ov_src[0] = (i32)sr.l; d->ov_src[1] = (i32)sr.t;
  d->ov_src[2] = (i32)sr.r; d->ov_src[3] = (i32)sr.b;
  d->ov_dst[0] = (i32)dr.l; d->ov_dst[1] = (i32)dr.t;
  d->ov_dst[2] = (i32)dr.r; d->ov_dst[3] = (i32)dr.b;
  d->ov_alpha = (flags & DDOVER_ALPHASRCCONSTOVERRIDE_) ? f.alpha_src : 255;
  d->ov_ks_set = ks_set; d->ov_ks_lo = ks_lo; d->ov_ks_hi = ks_hi;
  d->ov_kd_set = kd_set; d->ov_kd_lo = kd_lo; d->ov_kd_hi = kd_hi;
  d->ov_mirror_lr = mirror_lr;
  d->ov_mirror_ud = mirror_ud;
  if (flags & DDOVER_ADDDIRTYRECT_) ++d->ov_dirty;
  if (flags & DDOVER_SHOW_) d->ov_visible = 1;
  if (flags & DDOVER_HIDE_) d->ov_visible = 0;
  if (!registered) g_overlays[g_overlay_count++] = d;  // frontmost
  if (d->ov_visible || (flags & (DDOVER_HIDE_ | DDOVER_REFRESHALL_ |
                                 DDOVER_REFRESHDIRTYRECTS_)))
    dd_try_present_front();
  return DD_OK_;
}
int TRT_GUEST_ABI dds_UpdateOverlayDisplay(void* self, u32 flags) {
  dd_obj* d = (dd_obj*)self;
  if (!d || d->kind != 2 || !(d->caps & DDSCAPS_OVERLAY_))
    return DDERR_NOTAOVERLAYSURFACE_;
  if (flags & ~(DDOVER_REFRESHDIRTYRECTS_ | DDOVER_REFRESHALL_))
    return DDERR_UNSUPPORTED_;
  if (!d->ov_dest) return DDERR_NOOVERLAYDEST_;
  if (d->ov_visible) dd_try_present_front();
  return DD_OK_;
}
int TRT_GUEST_ABI dds_UpdateOverlayZOrder(void* self, u32 flags,
                                          void* ref_obj) {
  dd_obj* d = (dd_obj*)self;
  dd_obj* ref = (dd_obj*)ref_obj;
  if (!d || d->kind != 2 || !(d->caps & DDSCAPS_OVERLAY_))
    return DDERR_NOTAOVERLAYSURFACE_;
  if (flags > 5) return DDERR_INVALIDPARAM_;
  i32 idx = -1, ref_idx = -1;
  for (u32 i = 0; i < g_overlay_count; ++i) {
    if (g_overlays[i] == d) idx = (i32)i;
    if (ref && g_overlays[i] == ref) ref_idx = (i32)i;
  }
  if (idx < 0) return DDERR_NOOVERLAYDEST_;
  if ((flags == 4 || flags == 5) &&
      (!ref || ref == d || ref_idx < 0 || ref->ov_dest != d->ov_dest))
    return DDERR_INVALIDPARAM_;
  // Remove, then insert at the target slot (array is back-to-front).
  for (u32 i = (u32)idx + 1; i < g_overlay_count; ++i)
    g_overlays[i - 1] = g_overlays[i];
  --g_overlay_count;
  u32 at;
  switch (flags) {
    case 0: at = g_overlay_count; break;              // SENDTOFRONT
    case 1: at = 0; break;                            // SENDTOBACK
    case 2: at = (u32)idx + 1 > g_overlay_count       // MOVEFORWARD
                     ? g_overlay_count : (u32)idx + 1; break;
    case 3: at = idx > 0 ? (u32)idx - 1 : 0; break;   // MOVEBACKWARD
    default: {                                        // INSERTINFRONT/BACKOF
      i32 r = -1;
      for (u32 i = 0; i < g_overlay_count; ++i)
        if (g_overlays[i] == ref) r = (i32)i;
      at = flags == 4 ? (u32)r + 1 : (u32)r;
      break;
    }
  }
  for (u32 i = g_overlay_count; i > at; --i) g_overlays[i] = g_overlays[i - 1];
  g_overlays[at] = d;
  ++g_overlay_count;
  if (d->ov_visible) dd_try_present_front();
  return DD_OK_;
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

// ---- IDirectDrawGammaControl (5 slots: IUnknown 3, GetGammaRamp,
// SetGammaRamp). DDSGR_NO_CALIBRATION=0, DDSGR_CALIBRATE=1. ----
int TRT_GUEST_ABI ddgamma_GetGammaRamp(void* self, u32 flags, void* ramp) {
  dd_obj* g = (dd_obj*)self;
  if (!g || g->kind != 5 || !g->gamma_surf || !ramp)
    return DDERR_INVALIDPARAM_;
  if (flags != 0) return DDERR_INVALIDPARAM_;
  u16* out = (u16*)ramp;
  if (g->gamma_surf->gamma_set) {
    memcpy(out, g->gamma_surf->gamma, sizeof(g->gamma_surf->gamma));
  } else {
    for (u32 c = 0; c < 3; ++c)
      for (u32 i = 0; i < 256; ++i) out[c * 256 + i] = (u16)(i * 257);
  }
  return DD_OK_;
}
int TRT_GUEST_ABI ddgamma_SetGammaRamp(void* self, u32 flags,
                                       const void* ramp) {
  dd_obj* g = (dd_obj*)self;
  if (!g || g->kind != 5 || !g->gamma_surf || !ramp)
    return DDERR_INVALIDPARAM_;
  if (flags == 1) {  // DDSGR_CALIBRATE: no calibrator, cap stays clear
    log_line("ddraw: SetGammaRamp DDSGR_CALIBRATE named "
             "DDERR_UNSUPPORTED, ramp unchanged");
    return DDERR_UNSUPPORTED_;
  }
  if (flags != 0) return DDERR_INVALIDPARAM_;
  memcpy(g->gamma_surf->gamma, ramp, sizeof(g->gamma_surf->gamma));
  g->gamma_surf->gamma_set = 1;
  dd_try_present_front();  // DAC change is immediate when a host exists
  return DD_OK_;
}
const void* g_ddgamma_vtbl[5] = {
    (const void*)&dd_QI,                  // 0
    (const void*)&dd_AR,                  // 1
    (const void*)&dd_Rel,                 // 2
    (const void*)&ddgamma_GetGammaRamp,   // 3
    (const void*)&ddgamma_SetGammaRamp,   // 4
};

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
  // One device, callback actually invoked (guid=null is the primary
  // device, as in Wine): LPDDENUMCALLBACKW(guid, desc, name, ctx).
  if (!cb) return (u32)DDERR_INVALIDPARAM_;
  static const u16 k_desc[] = {'T','i','r','a','m','i','s','u',' ',
                               'D','i','r','e','c','t','D','r','a','w',0};
  static const u16 k_name[] = {'d','d','r','a','w','.','d','l','l',0};
  trt_call_guest(cb, 0, (u64)(uintptr_t)k_desc, (u64)(uintptr_t)k_name,
                 (u64)(uintptr_t)ctx);
  return DD_OK_;
}
u32 TRT_GUEST_ABI trt_DirectDrawEnumerateA(void* cb, void* ctx) {
  if (!cb) return (u32)DDERR_INVALIDPARAM_;
  static const char k_desc[] = "Tiramisu DirectDraw";
  static const char k_name[] = "ddraw.dll";
  trt_call_guest(cb, 0, (u64)(uintptr_t)k_desc, (u64)(uintptr_t)k_name,
                 (u64)(uintptr_t)ctx);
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
