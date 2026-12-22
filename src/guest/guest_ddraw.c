// tiramisu/src/guest/guest_ddraw.c
// Proves the DirectDraw bridge: the full ddraw lifecycle a 2D game runs —
// DirectDrawCreateEx -> SetCooperativeLevel -> SetDisplayMode ->
// CreateSurface (primary) -> Lock/write pixels/Unlock -> Flip.
// Every COM call goes through the vtable read from the object in memory.
// Returns a bitmask:
//   0x001 DirectDrawCreateEx returned an IDirectDraw7
//   0x002 SetCooperativeLevel accepted
//   0x004 SetDisplayMode accepted
//   0x008 CreateSurface (primary) returned a surface
//   0x010 Lock handed back a pixel pointer with a sane pitch
//   0x020 pixels written, Unlock accepted
//   0x040 GetPixelFormat reports 32bpp RGB masks
//   0x080 offscreen surface created
//   0x100 BltFast copied offscreen -> primary
//   0x200 Flip accepted
//   0x400 GetCaps reported blit capability
//   0x800 GetDisplayMode round-trips the mode
//   0x1000 clipper: CreateClipper + SetHWnd/GetHWnd/SetClipList/GetClipList
//   0x2000 QI IID gate + CreateEx IID gate (unknown -> E_NOINTERFACE/null)
//   0x4000 DDERR codes (NOPALETTEATTACHED/COLORKEYNOTSET/NODC foreign
//          ReleaseDC/NOTFOUND; GetDC itself succeeds since slice 5)
//   0x8000 BltFast dx/dy beyond dst: no crash, no write
//   0x10000 flip chain: COMPLEX|FLIP+backbuffer, GetAttachedSurface,
//           Flip x2 + override swap front/back stores, bad override named
//   0x20000 invalid caps: FLIP w/o COMPLEX, backbuffer count 4
//   0x40000 AddAttachedSurface/DeleteAttachedSurface real + named fails
//   0x80000 BltFast partial-dst + src-rect clip
//   0x100000 palette object: CreatePalette 8BIT, GetCaps/GetEntries/
//           SetEntries partial ranges, Initialize named, QI palette,
//           4BIT E_NOTIMPL, no-depth DDERR_INVALIDCAPS
//   0x200000 8bpp palette present: Set/GetPalette round-trip, Unlock
//           presents palette color, SetEntries alone presents nothing
//           (next Flip shows new color), primary palette wins over
//           backbuffer palette, detach -> DDERR_NOPALETTEATTACHED,
//           GetPixelFormat DDPF_PALETTEINDEXED8
//   0x400000 Blt subrect + nearest stretch + mirror L/R, outside untouched
//   0x800000 colorkey: Set/GetColorKey round-trip, KEYSRC/KEYDEST,
//           fx KEYSRCOVERRIDE, BltFast SRCCOLORKEY/DESTCOLORKEY
//   0x1000000 COLORFILL dst rect (x64 fx +104 and x86 fx +80 fill),
//           unsupported ROP/alpha/BltFast flags named, no write
//   0x2000000 format conversion 565/555/24/8pal -> 32 and 32 -> 565/24/8pal,
//           GetPixelFormat masks round-trip
//   0x4000000 clipper cliplist intersection (Blt/COLORFILL/BltFast),
//           GetCaps BLTSTRETCH|CANCLIP|COLORKEY|GDI set (slice 5)
//   0x8000000 BltFast negative dx/dy, Blt dst rect offscreen + src rect
//           outside source, same-surface overlapping scroll no smear
//   0x10000000 desc ABI: dwSize-keyed 108/116/120/124/136 layouts for
//           CreateSurface/GetSurfaceDesc/Lock/GetDisplayMode, unknown
//           dwSize DDERR_INVALIDPARAMS, bad Lock leaves surface usable
//   0x20000000 EnumDisplayModes callback (14 modes, filter, cancel),
//           DirectDrawEnumerateA callback, GetCaps zero-fill (driver
//           + HEL), GetAvailableVidMem (caps,total,free) accounting,
//           GetDeviceIdentifier offsets, surface caps2/3/4 zero
// Phase 2 (entry arg a==1, host hooks removed): flip chain created,
// Flip and primary Unlock return DDERR_NODIRECTDRAWSUPPORT and the
// failed Flip does not rotate; gamma QI/ramp still work stored.
// Bits 0x1/0x2/0x4/0x8/0x10.
// Phase 3 (a==2, slice 5): 0x1 GetDC draw->ReleaseDC->Blt/Flip pixel,
// 0x2 GetDC 565 + 8bpp palette sync, 0x4 gamma identity/invert/
// calibrate-named/caps, 0x8 overlay show/position, 0x10 overlay
// colorkey/const-alpha/hide/unsupported-named/FOURCC-named,
// 0x20 overlay z-order + EnumOverlayZOrders.
typedef unsigned int u32;
typedef int i32;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned long long u64;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

__attribute__((dllimport)) u32 GSTD DirectDrawCreateEx(void* guid,
                                                       void** out_dd,
                                                       const void* iid,
                                                       void* unk);
__attribute__((dllimport)) u32 GSTD DirectDrawEnumerateA(void* cb, void* ctx);
__attribute__((dllimport)) u32 GSTD SetPixel(void* hdc, i32 x, i32 y, u32 c);
__attribute__((dllimport)) u32 GSTD GetPixel(void* hdc, i32 x, i32 y);
__attribute__((dllimport)) void* GSTD CreateSolidBrush(u32 c);
__attribute__((dllimport)) void* GSTD SelectObject(void* hdc, void* obj);
__attribute__((dllimport)) i32 GSTD Rectangle(void* hdc, i32 l, i32 t, i32 r,
                                              i32 b);
__attribute__((dllimport)) i32 GSTD DeleteObject(void* obj);

static void* vmethod(void* obj, u32 slot) {
  void** vtbl = *(void***)obj;
  return vtbl[slot];
}

// GUID byte layout (Data1/2/3 little-endian, Data4 as-is).
static const u8 iid_dd7[16] = {0xC0,0x5E,0xE6,0x15,0x9C,0x3B,0xD2,0x11,
                               0xB9,0x2F,0x00,0x60,0x97,0x97,0xEA,0x5B};
static const u8 iid_surf7[16] = {0x80,0x5A,0x67,0x06,0x9B,0x3B,0xD2,0x11,
                                 0xB9,0x2F,0x00,0x60,0x97,0x97,0xEA,0x5B};
static const u8 iid_clipper[16] = {0x85,0xDB,0x14,0x6C,0x33,0xA7,0xCE,0x11,
                                   0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
static const u8 iid_palette[16] = {0x84,0xDB,0x14,0x6C,0x33,0xA7,0xCE,0x11,
                                   0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
static const u8 iid_gamma[16] = {0x3E,0x1C,0xC1,0x69,0x6B,0xB4,0xD1,0x11,
                                 0xAD,0x7A,0x00,0xC0,0x4F,0xC2,0x9B,0x4E};

static u32 qi(void* obj, const u8* iid, void** out) {
  return ((u32 GSTD (*)(void*, const void*, void**))vmethod(obj, 0))(obj, iid,
                                                                     out);
}
static u32 rel(void* obj) {
  return ((u32 GSTD (*)(void*))vmethod(obj, 2))(obj);
}
static void make_desc(u8* desc, u32 w, u32 h, u32 caps, u32 back_count) {
  for (u32 i = 0; i < 120; ++i) desc[i] = 0;
  *(u32*)(desc + 0) = 120;
  *(u32*)(desc + 4) = 0x00001007u | (back_count ? 0x20u : 0u);
  *(u32*)(desc + 8) = h;
  *(u32*)(desc + 12) = w;
  *(u32*)(desc + 20) = back_count;
  *(u32*)(desc + 72) = 32;
  *(u32*)(desc + 76) = 0x00000040;
  *(u32*)(desc + 84) = 32;
  *(u32*)(desc + 88) = 0x00FF0000;
  *(u32*)(desc + 92) = 0x0000FF00;
  *(u32*)(desc + 96) = 0x000000FF;
  *(u32*)(desc + 104) = caps;
}
static u32 create_surf(void* dd, u8* desc, void** out) {
  return ((u32 GSTD (*)(void*, void*, void**, void*))vmethod(dd, 6))(dd, desc,
                                                                     out, 0);
}
// Lock, fill w*h with color, Unlock; returns the Unlock hr (primary
// Unlock presents; backbuffer/offscreen Unlock does not).
static u32 fill_surf(void* surf, u32 w, u32 h, u32 color) {
  u8 sd[120];
  for (u32 i = 0; i < 120; ++i) sd[i] = 0;
  *(u32*)(sd + 0) = 120;
  if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(surf, 25))(
          surf, 0, sd, 0, 0) != 0)
    return 0xFFFFFFFFu;
  u8* px = *(u8**)(sd + 32);
  const u32 pitch = *(u32*)(sd + 16);
  if (!px) return 0xFFFFFFFFu;
  for (u32 y = 0; y < h; ++y) {
    u32* row = (u32*)(px + (u64)y * pitch);
    for (u32 x = 0; x < w; ++x) row[x] = color;
  }
  return ((u32 GSTD (*)(void*, void*))vmethod(surf, 32))(surf, 0);
}
// Lock, read one pixel, Unlock (primary Unlock presents the front).
static u32 read_px(void* surf, u32 x, u32 y, u32* unlock_hr) {
  u8 sd[120];
  for (u32 i = 0; i < 120; ++i) sd[i] = 0;
  *(u32*)(sd + 0) = 120;
  if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(surf, 25))(
          surf, 0, sd, 0, 0) != 0)
    return 0xDEADBEEFu;
  u8* px = *(u8**)(sd + 32);
  const u32 pitch = *(u32*)(sd + 16);
  const u32 v = px ? *(u32*)(px + (u64)y * pitch + x * 4) : 0xDEADBEEFu;
  const u32 hr = ((u32 GSTD (*)(void*, void*))vmethod(surf, 32))(surf, 0);
  if (unlock_hr) *unlock_hr = hr;
  return v;
}
static u32 flip_surf(void* surf, void* override_surf) {
  return ((u32 GSTD (*)(void*, void*, u32))vmethod(surf, 11))(surf,
                                                              override_surf, 0);
}
static u32 get_attached(void* surf, u32 caps, void** out) {
  u32 capstruct[4] = {caps, 0, 0, 0};
  return ((u32 GSTD (*)(void*, void*, void**))vmethod(surf, 12))(surf,
                                                                  capstruct,
                                                                  out);
}

static void make_desc8(u8* desc, u32 w, u32 h, u32 caps, u32 back_count) {
  make_desc(desc, w, h, caps, back_count);
  *(u32*)(desc + 76) = 0x00000020u;  // DDPF_PALETTEINDEXED8
  *(u32*)(desc + 84) = 8;
  *(u32*)(desc + 88) = 0;
  *(u32*)(desc + 92) = 0;
  *(u32*)(desc + 96) = 0;
}
// Lock, fill w*h with a palette index, Unlock; returns Unlock hr.
static u32 fill8_surf(void* surf, u32 w, u32 h, u8 idx) {
  u8 sd[120];
  for (u32 i = 0; i < 120; ++i) sd[i] = 0;
  *(u32*)(sd + 0) = 120;
  if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(surf, 25))(
          surf, 0, sd, 0, 0) != 0)
    return 0xFFFFFFFFu;
  u8* px = *(u8**)(sd + 32);
  const u32 pitch = *(u32*)(sd + 16);
  if (!px) return 0xFFFFFFFFu;
  for (u32 y = 0; y < h; ++y)
    for (u32 x = 0; x < w; ++x) px[(u64)y * pitch + x] = idx;
  return ((u32 GSTD (*)(void*, void*))vmethod(surf, 32))(surf, 0);
}
static u32 create_pal(void* dd, u32 flags, void* entries, void** out) {
  return ((u32 GSTD (*)(void*, u32, void*, void**, void*))vmethod(dd, 5))(
      dd, flags, entries, out, 0);
}
static u32 set_pal(void* surf, void* pal) {
  return ((u32 GSTD (*)(void*, void*))vmethod(surf, 31))(surf, pal);
}
static u32 get_pal(void* surf, void** out) {
  return ((u32 GSTD (*)(void*, void**))vmethod(surf, 20))(surf, out);
}

// ---- slice 3 helpers ----
static void make_desc_fmt(u8* desc, u32 w, u32 h, u32 caps, u32 bits,
                          u32 rm, u32 gm, u32 bm) {
  make_desc(desc, w, h, caps, 0);
  *(u32*)(desc + 76) = bits == 8 ? 0x20u : 0x40u;
  *(u32*)(desc + 84) = bits;
  *(u32*)(desc + 88) = rm;
  *(u32*)(desc + 92) = gm;
  *(u32*)(desc + 96) = bm;
}
static u8* lock_px(void* surf, u32* pitch_out) {
  u8 sd[120];
  for (u32 i = 0; i < 120; ++i) sd[i] = 0;
  *(u32*)(sd + 0) = 120;
  if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(surf, 25))(
          surf, 0, sd, 0, 0) != 0)
    return 0;
  *pitch_out = *(u32*)(sd + 16);
  return *(u8**)(sd + 32);
}
static u32 unlock_surf(void* surf) {
  return ((u32 GSTD (*)(void*, void*))vmethod(surf, 32))(surf, 0);
}
static void put_raw(void* surf, u32 x, u32 y, u32 bpp, u32 v) {
  u32 pitch = 0;
  u8* px = lock_px(surf, &pitch);
  if (!px) return;
  u8* p = px + (u64)y * pitch + (u64)x * bpp;
  for (u32 i = 0; i < bpp; ++i) p[i] = (u8)(v >> (8 * i));
  unlock_surf(surf);
}
static u32 get_raw(void* surf, u32 x, u32 y, u32 bpp) {
  u32 pitch = 0;
  u8* px = lock_px(surf, &pitch);
  if (!px) return 0xDEADBEEFu;
  u8* p = px + (u64)y * pitch + (u64)x * bpp;
  u32 v = 0;
  for (u32 i = 0; i < bpp; ++i) v |= (u32)p[i] << (8 * i);
  unlock_surf(surf);
  return v;
}
static void fill_raw(void* surf, u32 w, u32 h, u32 bpp, u32 v) {
  u32 pitch = 0;
  u8* px = lock_px(surf, &pitch);
  if (!px) return;
  for (u32 y = 0; y < h; ++y)
    for (u32 x = 0; x < w; ++x) {
      u8* p = px + (u64)y * pitch + (u64)x * bpp;
      for (u32 i = 0; i < bpp; ++i) p[i] = (u8)(v >> (8 * i));
    }
  unlock_surf(surf);
}
static u32 blt(void* dst, i32* dr, void* src, i32* sr, u32 flags, void* fx) {
  return ((u32 GSTD (*)(void*, void*, void*, void*, u32, void*))
          vmethod(dst, 5))(dst, dr, src, sr, flags, fx);
}
static u32 bltfast(void* dst, i32 dx, i32 dy, void* src, i32* sr, u32 flags) {
  return ((u32 GSTD (*)(void*, u32, u32, void*, void*, u32))vmethod(dst, 7))(
      dst, (u32)dx, (u32)dy, src, sr, flags);
}
static u32 set_ck(void* surf, u32 flags, u32 lo, u32 hi) {
  u32 ck[2] = {lo, hi};
  return ((u32 GSTD (*)(void*, u32, void*))vmethod(surf, 29))(surf, flags, ck);
}
static u32 get_ck(void* surf, u32 flags, u32* ck) {
  return ((u32 GSTD (*)(void*, u32, void*))vmethod(surf, 16))(surf, flags, ck);
}
// DDBLTFX x64 layout (dwSize=128): dwDDFX +4, dwROP +8, dwFillColor
// +104, ddckDestColorkey +112, ddckSrcColorkey +120.
static void make_fx(u8* fx, u32 ddfx, u32 rop, u32 fill, u32 dck, u32 sck) {
  for (u32 i = 0; i < 128; ++i) fx[i] = 0;
  *(u32*)(fx + 0) = 128;
  *(u32*)(fx + 4) = ddfx;
  *(u32*)(fx + 8) = rop;
  *(u32*)(fx + 104) = fill;
  *(u32*)(fx + 112) = dck;
  *(u32*)(fx + 116) = dck;
  *(u32*)(fx + 120) = sck;
  *(u32*)(fx + 124) = sck;
}

// Phase 2: host hooks removed. Present must fail named, chain intact.
static u32 guest_ddraw_nohost(void) {
  u32 bits = 0;
  void* dd = 0;
  if (DirectDrawCreateEx(0, &dd, iid_dd7, 0) != 0 || !dd) return 0;
  u8 desc[120];
  make_desc(desc, 64, 64, 0x200u | 0x10u | 0x8u, 1);
  void* prim = 0;
  void* back = 0;
  if (create_surf(dd, desc, &prim) == 0 && prim &&
      get_attached(prim, 0x4u, &back) == 0 && back && back != prim)
    bits |= 0x1u;
  if (!prim || !back) return bits;
  // primary Unlock with no host: named failure, not DD_OK
  if (fill_surf(prim, 64, 64, 0xFFFF0000u) == 0x887600DEu) bits |= 0x4u;
  fill_surf(back, 64, 64, 0xFF00FF00u);
  if (flip_surf(prim, 0) == 0x887600DEu) bits |= 0x2u;
  // failed Flip must not rotate: front is still red
  u32 uhr = 0;
  if (read_px(prim, 0, 0, &uhr) == 0xFFFF0000u && uhr == 0x887600DEu)
    bits |= 0x8u;
  // Gamma works stored even with no host: identity default, settable,
  // calibrate named unsupported. (Present attempts count nothing.)
  void* gamma = 0;
  if (qi(prim, iid_gamma, &gamma) == 0 && gamma) {
    static u16 ramp[768];
    u32 ok = 1;
    if (((u32 GSTD (*)(void*, u32, void*))vmethod(gamma, 3))(gamma, 0,
            ramp) != 0 || ramp[0] != 0 || ramp[128] != 128 * 257 ||
        ramp[767] != 65535)
      ok = 0;
    if (((u32 GSTD (*)(void*, u32, void*))vmethod(gamma, 4))(gamma, 0,
            ramp) != 0)
      ok = 0;
    if (((u32 GSTD (*)(void*, u32, void*))vmethod(gamma, 4))(gamma, 1,
            ramp) != 0x80004025u)
      ok = 0;
    if (ok) bits |= 0x10u;
    rel(gamma);
  }
  return bits;
}


// ---- slice 4 helpers: dwSize-keyed desc layouts + enumeration ----
static u32 pf_off_for(u32 size) { return (size == 116 || size == 136) ? 80 : 72; }
static u32 caps_off_for(u32 size) { return (size == 116 || size == 136) ? 112 : 104; }
static u32 lp_off_for(u32 size) {
  return size == 120 ? 32 : (size == 116 || size == 136) ? 40 : 36;
}
static void make_desc_sized(u8* desc, u32 size, u32 w, u32 h, u32 caps) {
  for (u32 i = 0; i < size; ++i) desc[i] = 0;
  *(u32*)(desc + 0) = size;
  *(u32*)(desc + 4) = 0x00001007u;  // CAPS|HEIGHT|WIDTH|PIXELFORMAT
  *(u32*)(desc + 8) = h;
  *(u32*)(desc + 12) = w;
  const u32 pf = pf_off_for(size);
  *(u32*)(desc + pf) = 32;
  *(u32*)(desc + pf + 4) = 0x00000040u;  // DDPF_RGB
  *(u32*)(desc + pf + 12) = 32;
  *(u32*)(desc + pf + 16) = 0x00FF0000u;
  *(u32*)(desc + pf + 20) = 0x0000FF00u;
  *(u32*)(desc + pf + 24) = 0x000000FFu;
  *(u32*)(desc + caps_off_for(size)) = caps;
}
static u32 g_mode_count, g_mode_ctx_ok, g_mode_saw_lo, g_mode_saw_hi;
static u32 GSTD mode_cb(void* desc, void* ctx) {
  const u8* d = (const u8*)desc;
  ++g_mode_count;
  if (ctx == (void*)(u64)0x1234) g_mode_ctx_ok = 1;
  if (*(const u32*)(d + 0) != 136) return 0;
  const u32 h = *(const u32*)(d + 8), w = *(const u32*)(d + 12);
  const u32 refresh = *(const u32*)(d + 24);
  const u32 bits = *(const u32*)(d + 92);  // pf+80, dwRGBBitCount+12
  if (refresh != 60) return 0;
  if (w == 640 && h == 480 && bits == 16) g_mode_saw_lo = 1;
  if (w == 1920 && h == 1080 && bits == 32) g_mode_saw_hi = 1;
  return 1;  // DDENUMRET_OK
}
static u32 g_cancel_count;
static u32 GSTD mode_cancel_cb(void* desc, void* ctx) {
  (void)desc; (void)ctx;
  ++g_cancel_count;
  return 0;  // DDENUMRET_CANCEL
}
static u32 g_enum_count, g_enum_ok;
static u32 GSTD device_cb(void* guid, const char* desc, const char* name,
                          void* ctx) {
  ++g_enum_count;
  if (!guid && desc && desc[0] && name && name[0] &&
      ctx == (void*)(u64)0x5678)
    g_enum_ok = 1;
  return 1;
}


// ---- slice 5: GetDC / overlay / gamma (phase 3, a==2) ----
static u32 get_dc(void* surf, void** out) {
  return ((u32 GSTD (*)(void*, void**))vmethod(surf, 17))(surf, out);
}
static u32 release_dc(void* surf, void* hdc) {
  return ((u32 GSTD (*)(void*, void*))vmethod(surf, 26))(surf, hdc);
}
static u32 update_overlay(void* ov, i32* sr, void* dest, i32* dr, u32 flags,
                          void* fx) {
  return ((u32 GSTD (*)(void*, void*, void*, void*, u32, void*))
          vmethod(ov, 33))(ov, sr, dest, dr, flags, fx);
}
static void* g_z_first;
static void* g_z_second;
static u32 g_z_count;
static u32 GSTD z_cb(void* surf, void* desc, void* ctx) {
  (void)desc;
  if (ctx != (void*)(u64)0x9999) return 0;
  if (g_z_count == 0) g_z_first = surf;
  if (g_z_count == 1) g_z_second = surf;
  ++g_z_count;
  return 1;  // DDENUMRET_OK
}
static u32 guest_ddraw_slice5(void) {
  u32 bits = 0;
  void* dd = 0;
  if (DirectDrawCreateEx(0, &dd, iid_dd7, 0) != 0 || !dd) return 0;
  u8 desc[120];
  make_desc(desc, 64, 64, 0x200u, 0);  // primary
  void* prim = 0;
  make_desc(desc, 64, 64, 0x40u, 0);   // offscreen (desc reused below)
  void* off = 0;
  make_desc(desc, 64, 64, 0x200u, 0);
  if (create_surf(dd, desc, &prim) != 0 || !prim) return 0;
  make_desc(desc, 64, 64, 0x40u, 0);
  if (create_surf(dd, desc, &off) != 0 || !off) return 0;
  if (fill_surf(prim, 64, 64, 0xFF000000u) != 0) return 0;  // present 1

  // 0x1 GetDC: GDI drawing lands in the surface.
  {
    u32 ok = 1;
    void* hdc = 0;
    if (get_dc(prim, &hdc) != 0 || !hdc) ok = 0;
    if (ok) {
      SetPixel(hdc, 0, 0, 0x000000FFu);  // COLORREF red
      if (GetPixel(hdc, 0, 0) != 0x000000FFu) ok = 0;
      void* brush = CreateSolidBrush(0x0000FF00u);  // COLORREF green
      if (!brush) ok = 0;
      else {
        SelectObject(hdc, brush);
        if (!Rectangle(hdc, 1, 0, 5, 3)) ok = 0;
      }
      void* hdc2 = (void*)0x1;
      if (get_dc(prim, &hdc2) != 0x8876026Cu || hdc2) ok = 0;
      u8 sd[120];
      for (u32 i = 0; i < 120; ++i) sd[i] = 0;
      *(u32*)(sd + 0) = 120;
      if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(prim, 25))(
              prim, 0, sd, 0, 0) != 0x8876021Cu)
        ok = 0;  // Lock while DC out: WASSTILLDRAWING
      void* from_dc = 0;
      if (((u32 GSTD (*)(void*, void*, void**))vmethod(dd, 24))(dd, hdc,
              &from_dc) != 0 || from_dc != prim)
        ok = 0;
      else rel(from_dc);
      if (release_dc(prim, (void*)(u64)0x1234) != 0x8876024Au) ok = 0;
      if (release_dc(prim, hdc) != 0) ok = 0;
      if (brush) DeleteObject(brush);
    }
    if (blt(off, 0, prim, 0, 0, 0) != 0) ok = 0;
    if (get_raw(off, 0, 0, 4) != 0xFFFF0000u) ok = 0;
    if (get_raw(off, 2, 1, 4) != 0xFF00FF00u) ok = 0;
    if (flip_surf(prim, 0) != 0) ok = 0;  // present 2: red front
    if (ok) bits |= 0x1u;
  }

  // 0x2 GetDC format sync: 565 encode + 8bpp palette index.
  {
    u32 ok = 1;
    void* s565 = 0;
    make_desc_fmt(desc, 8, 8, 0x40u, 16, 0xF800, 0x07E0, 0x001F);
    if (create_surf(dd, desc, &s565) != 0 || !s565) ok = 0;
    else {
      fill_raw(s565, 8, 8, 2, 0);
      void* hdc = 0;
      if (get_dc(s565, &hdc) != 0 || !hdc) ok = 0;
      else {
        SetPixel(hdc, 1, 1, 0x00FF0000u);  // COLORREF blue
        if (release_dc(s565, hdc) != 0) ok = 0;
      }
      if (get_raw(s565, 1, 1, 2) != 0x001Fu) ok = 0;
      rel(s565);
    }
    static u8 entries[256 * 4];
    for (u32 i = 0; i < 256 * 4; ++i) entries[i] = 0;
    entries[5 * 4 + 1] = 255;  // index 5 = green
    void* pal = 0;
    if (create_pal(dd, 0x4u, entries, &pal) != 0 || !pal) ok = 0;
    void* s8 = 0;
    make_desc8(desc, 8, 8, 0x40u, 0);
    if (create_surf(dd, desc, &s8) != 0 || !s8) ok = 0;
    if (ok && pal && s8) {
      if (set_pal(s8, pal) != 0) ok = 0;
      fill8_surf(s8, 8, 8, 0);
      void* hdc = 0;
      if (get_dc(s8, &hdc) != 0 || !hdc) ok = 0;
      else {
        SetPixel(hdc, 0, 0, 0x0000FF00u);  // green = palette index 5
        if (GetPixel(hdc, 0, 0) != 0x0000FF00u) ok = 0;
        if (release_dc(s8, hdc) != 0) ok = 0;
      }
      if (get_raw(s8, 0, 0, 1) != 5u) ok = 0;
    }
    if (s8) rel(s8);
    if (pal) rel(pal);
    if (ok) bits |= 0x2u;
  }

  // 0x4 gamma: identity, invert-red applied at present, calibrate
  // named, caps truthful, QI only from primary.
  {
    u32 ok = 1;
    void* gamma = 0;
    if (qi(prim, iid_gamma, &gamma) != 0 || !gamma) ok = 0;
    void* bad = (void*)0x1;
    if (qi(off, iid_gamma, &bad) != 0x80004002u || bad) ok = 0;
    u32 caps[64];
    for (u32 i = 0; i < 64; ++i) caps[i] = 0;
    caps[0] = 256;
    if (((u32 GSTD (*)(void*, void*, void*))vmethod(dd, 11))(dd, caps, 0) !=
            0 ||
        !(caps[1] & 0x400u) || !(caps[1] & 0x800u) ||
        !(caps[1] & 0x4000u) || (caps[1] & 0x2000u) ||
        !(caps[2] & 0x80u) || (caps[2] & 0x200u) || caps[17] < 16)
      ok = 0;  // GDI|OVERLAY|OVERLAYSTRETCH, no FOURCC, gamma, no calib
    static u16 ramp[768];
    if (gamma) {
      if (((u32 GSTD (*)(void*, u32, void*))vmethod(gamma, 3))(gamma, 0,
              ramp) != 0 || ramp[0] != 0 || ramp[128] != 128 * 257 ||
          ramp[512 + 255] != 65535)
        ok = 0;
    }
    if (fill_surf(prim, 64, 64, 0xFF804020u) != 0) ok = 0;  // present 3
    if (gamma) {
      for (u32 i = 0; i < 256; ++i) {
        ramp[i] = (u16)((255 - i) * 257);       // red inverted
        ramp[256 + i] = (u16)(i * 257);
        ramp[512 + i] = (u16)(i * 257);
      }
      if (((u32 GSTD (*)(void*, u32, void*))vmethod(gamma, 4))(gamma, 0,
              ramp) != 0)
        ok = 0;  // present 4: 0xFF7F4020
      if (flip_surf(prim, 0) != 0) ok = 0;  // present 5
      if (((u32 GSTD (*)(void*, u32, void*))vmethod(gamma, 4))(gamma, 1,
              ramp) != 0x80004025u)
        ok = 0;  // DDSGR_CALIBRATE named, ramp unchanged
      static u16 back[768];
      if (((u32 GSTD (*)(void*, u32, void*))vmethod(gamma, 3))(gamma, 0,
              back) != 0 || back[128] != 127 * 257)
        ok = 0;
      for (u32 c = 0; c < 3; ++c)
        for (u32 i = 0; i < 256; ++i) ramp[c * 256 + i] = (u16)(i * 257);
      if (((u32 GSTD (*)(void*, u32, void*))vmethod(gamma, 4))(gamma, 0,
              ramp) != 0)
        ok = 0;  // present 6: identity again
      rel(gamma);
    }
    if (ok) bits |= 0x4u;
  }

  // 0x8 overlay show + position (software composite at present).
  void* ov = 0;
  {
    u32 ok = 1;
    if (fill_surf(prim, 64, 64, 0xFF0000FFu) != 0) ok = 0;  // present 7
    make_desc(desc, 16, 16, 0x80u | 0x4000u, 0);  // OVERLAY|VIDEOMEMORY
    if (create_surf(dd, desc, &ov) != 0 || !ov) ok = 0;
    if (ov) {
      u32 scaps[4] = {0, 0, 0, 0};
      if (((u32 GSTD (*)(void*, void*))vmethod(ov, 14))(ov, scaps) != 0 ||
          !(scaps[0] & 0x80u))
        ok = 0;
      fill_surf(ov, 16, 16, 0xFFFF0000u);
      i32 dr[4] = {0, 0, 16, 16};
      if (update_overlay(ov, 0, prim, dr, 0x4000u, 0) != 0) ok = 0;
      // present 8: red overlay composited
      i32 x = -1, y = -1;
      if (((u32 GSTD (*)(void*, i32*, i32*))vmethod(ov, 19))(ov, &x, &y) !=
              0 || x != 0 || y != 0)
        ok = 0;
      if (((u32 GSTD (*)(void*, i32, i32))vmethod(ov, 30))(ov, 32, 32) != 0)
        ok = 0;  // present 9: blue
      x = y = -1;
      if (((u32 GSTD (*)(void*, i32*, i32*))vmethod(ov, 19))(ov, &x, &y) !=
              0 || x != 32 || y != 32)
        ok = 0;
      if (flip_surf(prim, 0) != 0) ok = 0;  // present 10: blue
      if (((u32 GSTD (*)(void*, i32, i32))vmethod(ov, 30))(ov, 0, 0) != 0)
        ok = 0;  // present 11: red
    }
    if (ok) bits |= 0x8u;
  }

  // 0x10 overlay colorkey / const-alpha / hide / named unsupported.
  if (ov) {
    u32 ok = 1;
    i32 dr[4] = {0, 0, 16, 16};
    if (set_ck(ov, 0x10u, 0xFFFF0000u, 0xFFFF0000u) != 0) ok = 0;
    put_raw(ov, 0, 0, 4, 0xFF00FF00u);
    if (update_overlay(ov, 0, prim, dr, 0x1000u | 0x4000u, 0) != 0) ok = 0;
    // present 12: green corner, red keyed out
    fill_surf(ov, 16, 16, 0xFFFFFFFFu);
    u8 fx[80];
    for (u32 i = 0; i < 80; ++i) fx[i] = 0;
    *(u32*)(fx + 0) = 80;
    *(u32*)(fx + 32) = 8;    // dwAlphaSrcConstBitDepth (x64 layout)
    *(u32*)(fx + 36) = 128;  // dwAlphaSrcConst
    if (update_overlay(ov, 0, prim, dr, 0x40u | 0x4000u, fx) != 0) ok = 0;
    // present 13: white@128 over blue = 0xFF8080FF
    if (update_overlay(ov, 0, prim, dr, 0x20u | 0x4000u, 0) != 0x80004025u)
      ok = 0;  // DDOVER_ALPHASRC named, state unchanged, no present
    if (update_overlay(off, 0, prim, dr, 0x4000u, 0) != 0x88760244u) ok = 0;
    i32 x = 0, y = 0;
    if (((u32 GSTD (*)(void*, i32*, i32*))vmethod(off, 19))(off, &x, &y) !=
        0x88760244u)
      ok = 0;
    if (((u32 GSTD (*)(void*, i32, i32))vmethod(off, 30))(off, 0, 0) !=
        0x88760244u)
      ok = 0;
    // FOURCC (YUV) overlay format: named, never silently RGB.
    make_desc(desc, 16, 16, 0x80u, 0);
    *(u32*)(desc + 76) = 0x4u;          // DDPF_FOURCC
    *(u32*)(desc + 80) = 0x32595559u;   // 'YUY2'
    void* yuv = (void*)0x1;
    if (create_surf(dd, desc, &yuv) != 0x88760091u || yuv) ok = 0;
    if (update_overlay(ov, 0, prim, dr, 0x200u, 0) != 0) ok = 0;
    // present 14: hidden, blue
    u32 caps[64];
    for (u32 i = 0; i < 64; ++i) caps[i] = 0;
    caps[0] = 256;
    if (((u32 GSTD (*)(void*, void*, void*))vmethod(dd, 11))(dd, caps, 0) !=
            0 || caps[18] != 0)
      ok = 0;  // dwCurrVisibleOverlays truthful after hide
    if (ok) bits |= 0x10u;
  }

  // 0x20 overlay z-order + enumeration.
  if (ov) {
    u32 ok = 1;
    void* ovb = 0;
    make_desc(desc, 16, 16, 0x80u | 0x4000u, 0);
    if (create_surf(dd, desc, &ovb) != 0 || !ovb) ok = 0;
    if (ovb) {
      i32 dr[4] = {0, 0, 16, 16};
      fill_surf(ov, 16, 16, 0xFFFF0000u);
      fill_surf(ovb, 16, 16, 0xFF00FF00u);
      if (update_overlay(ov, 0, prim, dr, 0x4000u, 0) != 0) ok = 0;
      // present 15: red
      if (update_overlay(ovb, 0, prim, dr, 0x4000u, 0) != 0) ok = 0;
      // present 16: green in front
      if (((u32 GSTD (*)(void*, u32, void*))vmethod(ov, 35))(ov, 0, 0) != 0)
        ok = 0;  // SENDTOFRONT, present 17: red
      g_z_first = g_z_second = 0;
      g_z_count = 0;
      if (((u32 GSTD (*)(void*, u32, void*, void*))vmethod(prim, 10))(
              prim, 1, (void*)(u64)0x9999, (void*)z_cb) != 0 ||
          g_z_count != 2 || g_z_first != ov || g_z_second != ovb)
        ok = 0;  // FRONTTOBACK enumeration
      if (((u32 GSTD (*)(void*, u32, void*))vmethod(ovb, 35))(ovb, 4, ov) !=
          0)
        ok = 0;  // INSERTINFRONTOF, present 18: green
      if (update_overlay(ov, 0, prim, dr, 0x200u, 0) != 0) ok = 0;
      // present 19: green still
      if (update_overlay(ovb, 0, prim, dr, 0x200u, 0) != 0) ok = 0;
      // present 20: blue
      rel(ovb);
    }
    if (ok) bits |= 0x20u;
  }
  if (ov) rel(ov);
  if (off) rel(off);
  return bits;
}

u32 GSTD guest_ddraw_main(u64 a, u64 b, u64 c) {
  (void)b; (void)c;
  if (a == 1) return guest_ddraw_nohost();
  if (a == 2) return guest_ddraw_slice5();
  u32 bits = 0;

  // 1. device (DirectDrawCreateEx -> IDirectDraw7)
  void* dd = 0;
  if (DirectDrawCreateEx(0, &dd, iid_dd7, 0) == 0 && dd) bits |= 0x001u;

  // 2. SetCooperativeLevel (slot 20)
  if (dd) {
    if (((u32 GSTD (*)(void*, void*, u32))vmethod(dd, 20))(dd, (void*)0x1234,
                                                          0x11) == 0)
      bits |= 0x002u;  // DDSCL_FULLSCREEN|EXCLUSIVE|ALLOWREBOOT
  }

  // 3. SetDisplayMode (slot 21)
  if (dd) {
    if (((u32 GSTD (*)(void*, u32, u32, u32, u32, u32))vmethod(dd, 21))
            (dd, 1280, 720, 32, 0, 0) == 0)
      bits |= 0x004u;
  }

  // 4. primary surface (slot 6). DDSURFACEDESC2 x64:
  //    +0 dwSize(120), +4 dwFlags, +8 dwHeight, +12 dwWidth,
  //    +72 DDPIXELFORMAT (32 bytes), +104 ddsCaps (12 bytes)
  u8 desc[120];
  for (u32 i = 0; i < 120; ++i) desc[i] = 0;
  *(u32*)(desc + 0) = 120;                       // dwSize
  *(u32*)(desc + 4) = 0x00000001 | 0x00000002 |  // CAPS|HEIGHT|WIDTH
                      0x00000004 | 0x00001000;   // |PIXELFORMAT
  *(u32*)(desc + 8) = 720;                       // dwHeight
  *(u32*)(desc + 12) = 1280;                     // dwWidth
  *(u32*)(desc + 72) = 32;                       // DDPIXELFORMAT.dwSize
  *(u32*)(desc + 76) = 0x00000040;               // DDPF_RGB
  *(u32*)(desc + 80) = 0;                        // no FOURCC
  *(u32*)(desc + 84) = 32;                       // 32 bpp
  *(u32*)(desc + 88) = 0x00FF0000;               // R mask
  *(u32*)(desc + 92) = 0x0000FF00;               // G mask
  *(u32*)(desc + 96) = 0x000000FF;               // B mask
  *(u32*)(desc + 104) = 0x00000200;              // DDSCAPS_PRIMARYSURFACE

  void* prim = 0;
  if (dd) {
    const u32 hr = ((u32 GSTD (*)(void*, void*, void**, void*))vmethod(dd, 6))
                       (dd, desc, &prim, 0);
    if (hr == 0 && prim) bits |= 0x008u;
  }

  // 5. Lock (slot 25) -> pixel pointer
  u8* px = 0;
  u32 pitch = 0;
  if (prim) {
    u8 sd[120];
    for (u32 i = 0; i < 120; ++i) sd[i] = 0;
    *(u32*)(sd + 0) = 120;
    const u32 hr = ((u32 GSTD (*)(void*, void*, void*, u32, void*))
                    vmethod(prim, 25))(prim, 0, sd, 0, 0);
    if (hr == 0) {
      px = *(u8**)(sd + 32);   // lpSurface
      pitch = *(u32*)(sd + 16); // lPitch
      if (px && pitch >= 1280 * 4) bits |= 0x010u;
    }
  }

  // 6. write a gradient, Unlock (slot 32)
  if (px) {
    for (u32 y = 0; y < 720; ++y) {
      u8* row = px + (u64)y * pitch;
      for (u32 x = 0; x < 1280; ++x) {
        u32* p = (u32*)(row + x * 4);
        *p = 0xFF000000u | (x << 16) | (y << 8) | 0x40u;
      }
    }
    if (((u32 GSTD (*)(void*, void*))vmethod(prim, 32))(prim, 0) == 0)
      bits |= 0x020u;
  }

  // 7. GetPixelFormat (slot 21)
  if (prim) {
    u32 pfd[8];
    for (u32 i = 0; i < 8; ++i) pfd[i] = 0;
    if (((u32 GSTD (*)(void*, void*))vmethod(prim, 21))(prim, pfd) == 0 &&
        pfd[3] == 32 && pfd[4] == 0x00FF0000)
      bits |= 0x040u;
  }

  // 8. offscreen surface (same desc minus the primary cap)
  void* off = 0;
  *(u32*)(desc + 104) = 0x00000800;  // DDSCAPS_SYSTEMMEMORY
  if (dd) {
    const u32 hr = ((u32 GSTD (*)(void*, void*, void**, void*))vmethod(dd, 6))
                       (dd, desc, &off, 0);
    if (hr == 0 && off) bits |= 0x080u;
  }

  // 9. BltFast offscreen -> primary (slot 7). The offscreen must have
  //    content: lock, write, unlock first.
  if (off) {
    u8 sd[120];
    for (u32 i = 0; i < 120; ++i) sd[i] = 0;
    *(u32*)(sd + 0) = 120;
    if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(off, 25))
            (off, 0, sd, 0, 0) == 0) {
      u8* opx = *(u8**)(sd + 32);
      if (opx) {
        for (u32 y = 0; y < 64; ++y) {
          u32* row = (u32*)(opx + (u64)y * (*(u32*)(sd + 16)));
          for (u32 x = 0; x < 64; ++x) row[x] = 0xFF00FF00u;
        }
      }
      ((u32 GSTD (*)(void*, void*))vmethod(off, 32))(off, 0);
      // BltFast(dstx=100, dsty=100, off, 0, 0)
      if (((u32 GSTD (*)(void*, u32, u32, void*, void*, u32))
           vmethod(prim, 7))(prim, 100, 100, off, 0, 0) == 0)
        bits |= 0x100u;
    }
  }

  // 10. Flip (slot 11)
  if (prim) {
    if (((u32 GSTD (*)(void*, void*, u32))vmethod(prim, 11))(prim, 0, 0) == 0)
      bits |= 0x200u;
  }

  // 11. GetCaps (slot 11 on the DirectDraw object)
  if (dd) {
    u32 caps[64];
    for (u32 i = 0; i < 64; ++i) caps[i] = 0;
    caps[0] = 256;  // dwSize
    if (((u32 GSTD (*)(void*, void*, void*))vmethod(dd, 11))(dd, caps, 0) ==
            0 &&
        (caps[1] & 0x00000040u) /* DDCAPS_BLT */)
      bits |= 0x400u;
  }

  // 12. GetDisplayMode (slot 12)
  if (dd) {
    u8 dm[120];
    for (u32 i = 0; i < 120; ++i) dm[i] = 0;
    *(u32*)(dm + 0) = 120;
    if (((u32 GSTD (*)(void*, void*))vmethod(dd, 12))(dd, dm) == 0 &&
        *(u32*)(dm + 8) == 720 && *(u32*)(dm + 12) == 1280)
      bits |= 0x800u;
  }

  // 13. clipper: full IDirectDrawClipper vtable (ddraw.h order):
  //     GetClipList(3) GetHWnd(4) Initialize(5) IsClipListChanged(6)
  //     SetClipList(7) SetHWnd(8, flags+hwnd).
  if (dd) {
    void* clip = 0;
    if (((u32 GSTD (*)(void*, u32, void**, void*))vmethod(dd, 4))(dd, 0, &clip,
                                                                  0) == 0 &&
        clip) {
      u32 ok = 1;
      if (((u32 GSTD (*)(void*, u32, u64))vmethod(clip, 8))(clip, 0, 0x77) != 0)
        ok = 0;
      u64 hwnd = 0;
      if (((u32 GSTD (*)(void*, u64*))vmethod(clip, 4))(clip, &hwnd) != 0 ||
          hwnd != 0x77)
        ok = 0;
      // RGNDATA: dwSize,iType,nCount,nRgnSize,rcBound[4],rects...
      u32 rgn[12] = {32, 1, 1, 16, 0, 0, 640, 480, 10, 20, 30, 40};
      if (((u32 GSTD (*)(void*, const void*, u32))vmethod(clip, 7))(clip, rgn,
                                                                    0) != 0)
        ok = 0;
      u32 changed = 0;
      if (((u32 GSTD (*)(void*, u32*))vmethod(clip, 6))(clip, &changed) != 0 ||
          !changed)
        ok = 0;
      u32 back[12] = {0};
      u32 sz = sizeof(back);
      if (((u32 GSTD (*)(void*, void*, void*, u32*))vmethod(clip, 3))(
              clip, 0, back, &sz) != 0 ||
          sz != sizeof(rgn) || back[2] != 1 || back[8] != 10 || back[11] != 40)
        ok = 0;
      if (ok) bits |= 0x1000u;
    }
  }

  // 14. QI IID gate + CreateEx IID gate.
  if (dd && prim) {
    u32 ok = 1;
    void* out = (void*)0x1;
    if (qi(dd, iid_gamma, &out) != 0x80004002u || out) ok = 0;
    out = 0;
    if (qi(dd, iid_dd7, &out) != 0 || out != dd) ok = 0; else rel(out);
    out = 0;
    if (qi(prim, iid_gamma, &out) != 0 || !out || out == prim) ok = 0;
    else rel(out);  // GammaControl from the primary (slice 5)
    out = 0;
    if (qi(prim, iid_surf7, &out) != 0 || out != prim) ok = 0; else rel(out);
    void* clip2 = 0;
    if (((u32 GSTD (*)(void*, u32, void**, void*))vmethod(dd, 4))(dd, 0,
            &clip2, 0) == 0 && clip2) {
      out = 0;
      if (qi(clip2, iid_clipper, &out) != 0 || out != clip2) ok = 0;
      else rel(out);
      out = (void*)0x1;
      if (qi(clip2, iid_surf7, &out) != 0x80004002u || out) ok = 0;
      rel(clip2);
    } else ok = 0;
    void* dd_bad = (void*)0x1;
    if (DirectDrawCreateEx(0, &dd_bad, iid_gamma, 0) != 0x80004002u || dd_bad)
      ok = 0;
    if (ok) bits |= 0x2000u;
  }

  // 15. DDERR codes on the plain (chainless) primary + DD object.
  if (dd && prim) {
    u32 ok = 1;
    void* out = (void*)0x1;
    if (get_attached(prim, 0x4u, &out) != 0x887600FFu || out) ok = 0;
    out = (void*)0x1;
    if (((u32 GSTD (*)(void*, void**))vmethod(prim, 20))(prim, &out) !=
            0x8876023Cu || out) ok = 0;  // GetPalette
    u32 ck[2] = {0, 0};
    if (((u32 GSTD (*)(void*, u32, void*))vmethod(prim, 16))(prim, 0x8, ck) !=
            0x88760190u) ok = 0;  // GetColorKey
    void* hdc = 0;
    if (((u32 GSTD (*)(void*, void**))vmethod(prim, 17))(prim, &hdc) != 0 ||
        !hdc)
      ok = 0;  // GetDC succeeds (slice 5)
    else if (((u32 GSTD (*)(void*, void*))vmethod(prim, 26))(prim, hdc) != 0)
      ok = 0;  // ReleaseDC
    if (((u32 GSTD (*)(void*, void*))vmethod(prim, 26))(prim,
            (void*)(u64)0x1234) != 0x8876024Au)
      ok = 0;  // ReleaseDC of a foreign DC is DDERR_NODC
    u32 pdsz = 0;
    if (((u32 GSTD (*)(void*, const void*, void*, u32*))vmethod(prim, 41))(
            prim, iid_dd7, 0, &pdsz) != 0x887600FFu) ok = 0;  // GetPrivateData
    out = (void*)0x1;
    if (((u32 GSTD (*)(void*, u64, void**))vmethod(dd, 24))(dd, 0, &out) !=
            0x887600FFu || out) ok = 0;  // GetSurfaceFromDC
    if (ok) bits |= 0x4000u;
  }

  // 16. BltFast far beyond the destination: no crash, no write.
  if (prim && off) {
    const u32 hr = ((u32 GSTD (*)(void*, u32, u32, void*, void*, u32))
                    vmethod(prim, 7))(prim, 100000, 100000, off, 0, 0);
    u32 uhr = 0;
    const u32 px0 = read_px(prim, 0, 0, &uhr);
    if (hr == 0 && uhr == 0 && px0 == 0xFF000040u) bits |= 0x8000u;
  }

  // 17. Invalid flip caps are named DDERR_INVALIDCAPS, out null.
  if (dd) {
    u32 ok = 1;
    u8 d2[120];
    void* out = (void*)0x1;
    make_desc(d2, 64, 64, 0x200u | 0x10u, 1);  // FLIP without COMPLEX
    if (create_surf(dd, d2, &out) != 0x88760064u || out) ok = 0;
    out = (void*)0x1;
    make_desc(d2, 64, 64, 0x200u | 0x10u | 0x8u, 4);  // count > 3
    if (create_surf(dd, d2, &out) != 0x88760064u || out) ok = 0;
    if (ok) bits |= 0x20000u;
  }

  // 18. Flip chain: front red, back green, Flip swaps stores.
  void* chain = 0;
  void* back = 0;
  if (dd) {
    u8 d2[120];
    make_desc(d2, 64, 64, 0x200u | 0x10u | 0x8u, 1);
    u32 ok = 1;
    if (create_surf(dd, d2, &chain) != 0 || !chain) ok = 0;
    if (ok && (get_attached(chain, 0x4u, &back) != 0 || !back || back == chain))
      ok = 0;
    void* out = (void*)0x1;
    if (ok && (get_attached(chain, 0x200u, &out) != 0x887600FFu || out))
      ok = 0;
    if (ok && fill_surf(chain, 64, 64, 0xFFFF0000u) != 0) ok = 0;
    if (ok && fill_surf(back, 64, 64, 0xFF00FF00u) != 0) ok = 0;
    u32 uhr = 0;
    if (ok && flip_surf(chain, 0) != 0) ok = 0;
    if (ok && read_px(chain, 0, 0, &uhr) != 0xFF00FF00u) ok = 0;
    if (ok && flip_surf(chain, 0) != 0) ok = 0;
    if (ok && read_px(chain, 0, 0, &uhr) != 0xFFFF0000u) ok = 0;
    if (ok && flip_surf(chain, off) != 0x80070057u) ok = 0;  // bad override
    if (ok && flip_surf(chain, back) != 0) ok = 0;           // override
    if (ok && read_px(chain, 0, 0, &uhr) != 0xFF00FF00u) ok = 0;
    if (ok) bits |= 0x10000u;
  }

  // 19. Add/DeleteAttachedSurface real; second attach named.
  if (dd && chain) {
    u8 d2[120];
    void* a_surf = 0;
    void* b_surf = 0;
    make_desc(d2, 64, 64, 0x800u, 0);
    u32 ok = 1;
    if (create_surf(dd, d2, &a_surf) != 0 || !a_surf) ok = 0;
    if (create_surf(dd, d2, &b_surf) != 0 || !b_surf) ok = 0;
    if (ok && ((u32 GSTD (*)(void*, void*))vmethod(a_surf, 3))(a_surf,
            b_surf) != 0) ok = 0;
    void* out = 0;
    if (ok && (get_attached(a_surf, 0x800u, &out) != 0 || out != b_surf))
      ok = 0;
    if (ok) rel(out);
    if (ok && ((u32 GSTD (*)(void*, void*))vmethod(a_surf, 3))(a_surf,
            off) != 0x8876000Au) ok = 0;  // already has attached
    if (ok && ((u32 GSTD (*)(void*, void*))vmethod(chain, 3))(chain,
            off) != 0x8876000Au) ok = 0;  // chain already has backbuffer
    if (ok && ((u32 GSTD (*)(void*, u32, void*))vmethod(a_surf, 8))(a_surf,
            0, b_surf) != 0) ok = 0;
    out = (void*)0x1;
    if (ok && (get_attached(a_surf, 0x800u, &out) != 0x887600FFu || out))
      ok = 0;
    if (ok && ((u32 GSTD (*)(void*, u32, void*))vmethod(a_surf, 8))(a_surf,
            0, b_surf) != 0x887601CCu) ok = 0;  // not attached anymore
    if (ok) bits |= 0x40000u;
  }

  // 20. BltFast partial destination + src rect hanging off the source.
  if (dd && chain) {
    u8 d2[120];
    void* src = 0;
    make_desc(d2, 64, 64, 0x800u, 0);
    u32 ok = 1;
    if (create_surf(dd, d2, &src) != 0 || !src) ok = 0;
    if (ok && fill_surf(src, 64, 64, 0xFF0000FFu) != 0) ok = 0;
    i32 rect[4] = {0, 0, 64, 64};
    if (ok && ((u32 GSTD (*)(void*, u32, u32, void*, void*, u32))
               vmethod(chain, 7))(chain, 60, 60, src, rect, 0) != 0) ok = 0;
    u32 uhr = 0;
    if (ok && read_px(chain, 63, 63, &uhr) != 0xFF0000FFu) ok = 0;
    // front pixel (0,0) still green: read via a second lock would
    // present again; the host capture sequence pins it instead.
    i32 rect2[4] = {60, 60, 100, 100};
    if (ok && ((u32 GSTD (*)(void*, u32, u32, void*, void*, u32))
               vmethod(chain, 7))(chain, 0, 0, src, rect2, 0) != 0) ok = 0;
    if (ok && read_px(chain, 0, 0, &uhr) != 0xFF0000FFu) ok = 0;
    if (ok && read_px(chain, 4, 0, &uhr) != 0xFF00FF00u) ok = 0;
    if (ok) bits |= 0x80000u;
  }

  // 21. Palette object: create/entries/caps/QI/named depths.
  void* pal = 0;
  if (dd) {
    u32 ok = 1;
    u8 entries[256 * 4];
    for (u32 i = 0; i < 256 * 4; ++i) entries[i] = 0;
    entries[1 * 4 + 0] = 255;  // index 1 = red (R,G,B,flags)
    entries[2 * 4 + 1] = 255;  // index 2 = green
    // DDPCAPS_8BIT|ALLOW256|INITIALIZE|PRIMARYSURFACE
    if (create_pal(dd, 0x4u | 0x40u | 0x8u | 0x10u, entries, &pal) != 0 ||
        !pal)
      ok = 0;
    u32 caps = 0;
    if (ok && ((u32 GSTD (*)(void*, u32*))vmethod(pal, 3))(pal, &caps) != 0)
      ok = 0;
    if (ok && !(caps & 0x4u) ) ok = 0;
    u8 got[4 * 4];
    for (u32 i = 0; i < 16; ++i) got[i] = 0xEE;
    if (ok && ((u32 GSTD (*)(void*, u32, u32, u32, void*))vmethod(pal, 4))(
                  pal, 0, 1, 2, got) != 0)
      ok = 0;
    if (ok && (got[0] != 255 || got[1] != 0 || got[4] != 0 || got[5] != 255))
      ok = 0;
    // partial SetEntries: index 3 = blue, neighbours untouched
    u8 blue[4] = {0, 0, 255, 0};
    if (ok && ((u32 GSTD (*)(void*, u32, u32, u32, const void*))
               vmethod(pal, 6))(pal, 0, 3, 1, blue) != 0)
      ok = 0;
    u8 got3[4] = {0, 0, 0, 0};
    if (ok && ((u32 GSTD (*)(void*, u32, u32, u32, void*))vmethod(pal, 4))(
                  pal, 0, 3, 1, got3) != 0)
      ok = 0;
    if (ok && (got3[0] != 0 || got3[1] != 0 || got3[2] != 255)) ok = 0;
    // out-of-range entries named
    if (ok && ((u32 GSTD (*)(void*, u32, u32, u32, const void*))
               vmethod(pal, 6))(pal, 0, 255, 2, blue) != 0x80070057u)
      ok = 0;
    if (ok && ((u32 GSTD (*)(void*, void*, u32, void*))vmethod(pal, 5))(
                  pal, dd, 0x4u, entries) != 0x88760005u)
      ok = 0;  // Initialize again -> DDERR_ALREADYINITIALIZED
    void* out = 0;
    if (ok && (qi(pal, iid_palette, &out) != 0 || out != pal)) ok = 0;
    else if (out) rel(out);
    out = (void*)0x1;
    if (ok && (qi(pal, iid_gamma, &out) != 0x80004002u || out)) ok = 0;
    out = (void*)0x1;
    if (create_pal(dd, 0x1u, entries, &out) != 0x80004001u || out)
      ok = 0;  // DDPCAPS_4BIT -> E_NOTIMPL named
    out = (void*)0x1;
    if (create_pal(dd, 0x40u, entries, &out) != 0x88760064u || out)
      ok = 0;  // no depth -> DDERR_INVALIDCAPS
    if (ok) bits |= 0x100000u;
  }

  // 22. 8bpp palette present. Present sequence (host-pinned):
  //     Unlock idx1 -> red; SetEntries idx1=blue (NO present);
  //     Flip -> blue; chain Flip -> red (primary palette wins).
  if (dd && pal) {
    u32 ok = 1;
    u8 d2[120];
    void* prim8 = 0;
    make_desc8(d2, 64, 64, 0x200u, 0);
    if (create_surf(dd, d2, &prim8) != 0 || !prim8) ok = 0;
    u32 pfd[8];
    for (u32 i = 0; i < 8; ++i) pfd[i] = 0;
    if (ok && (((u32 GSTD (*)(void*, void*))vmethod(prim8, 21))(prim8, pfd) !=
                   0 ||
               pfd[1] != 0x20u || pfd[3] != 8 || pfd[4] != 0))
      ok = 0;  // DDPF_PALETTEINDEXED8, 8bpp, no RGB masks
    if (ok && set_pal(prim8, pal) != 0) ok = 0;
    void* got_pal = 0;
    if (ok && (get_pal(prim8, &got_pal) != 0 || got_pal != pal)) ok = 0;
    if (got_pal) rel(got_pal);
    if (ok && fill8_surf(prim8, 64, 64, 1) != 0) ok = 0;  // Unlock: red
    u8 blue[4] = {0, 0, 255, 0};
    if (ok && ((u32 GSTD (*)(void*, u32, u32, u32, const void*))
               vmethod(pal, 6))(pal, 0, 1, 1, blue) != 0)
      ok = 0;  // recolor index 1; must not present by itself
    if (ok && flip_surf(prim8, 0) != 0) ok = 0;  // Flip: blue now
    // detach -> GetPalette named again; reattach for the chain test
    if (ok && set_pal(prim8, 0) != 0) ok = 0;
    got_pal = (void*)0x1;
    if (ok && (get_pal(prim8, &got_pal) != 0x8876023Cu || got_pal)) ok = 0;
    // restore index 1 = red, then chain: primary pal (red) vs
    // backbuffer pal (green at index 1); Flip must present red.
    u8 red[4] = {255, 0, 0, 0};
    if (ok && ((u32 GSTD (*)(void*, u32, u32, u32, const void*))
               vmethod(pal, 6))(pal, 0, 1, 1, red) != 0)
      ok = 0;
    u8 entries_b[256 * 4];
    for (u32 i = 0; i < 256 * 4; ++i) entries_b[i] = 0;
    entries_b[1 * 4 + 1] = 255;  // backbuffer palette: index 1 = green
    void* pal_b = 0;
    if (ok && (create_pal(dd, 0x4u | 0x40u, entries_b, &pal_b) != 0 || !pal_b))
      ok = 0;
    void* chain8 = 0;
    void* back8 = 0;
    make_desc8(d2, 64, 64, 0x200u | 0x10u | 0x8u, 1);
    if (ok && (create_surf(dd, d2, &chain8) != 0 || !chain8)) ok = 0;
    if (ok && (get_attached(chain8, 0x4u, &back8) != 0 || !back8)) ok = 0;
    if (ok && set_pal(chain8, pal) != 0) ok = 0;
    if (ok && set_pal(back8, pal_b) != 0) ok = 0;
    if (ok && fill8_surf(back8, 64, 64, 1) != 0) ok = 0;  // no present
    if (ok && flip_surf(chain8, 0) != 0) ok = 0;  // presents red
    if (back8) rel(back8);
    if (pal_b) rel(pal_b);
    if (ok) bits |= 0x200000u;
  }
  if (pal) rel(pal);

  // 23. Blt subrect + stretch + mirror (all offscreen, no presents).
  if (dd) {
    u8 d2[120];
    void* src = 0;
    void* dst = 0;
    u32 ok = 1;
    make_desc(d2, 4, 4, 0x800u, 0);
    if (create_surf(dd, d2, &src) != 0 || !src) ok = 0;
    make_desc(d2, 8, 8, 0x800u, 0);
    if (create_surf(dd, d2, &dst) != 0 || !dst) ok = 0;
    if (ok) {
      fill_raw(src, 4, 4, 4, 0xFF000000u);
      put_raw(src, 1, 1, 4, 0xFFFF0000u);  // red
      put_raw(src, 2, 1, 4, 0xFF00FF00u);  // green
      put_raw(src, 1, 2, 4, 0xFF0000FFu);  // blue
      put_raw(src, 2, 2, 4, 0xFFFFFFFFu);  // white
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      i32 dr[4] = {2, 2, 6, 6};
      i32 sr[4] = {1, 1, 3, 3};
      if (blt(dst, dr, src, sr, 0, 0) != 0) ok = 0;  // 2x2 -> 4x4 stretch
      if (get_raw(dst, 2, 2, 4) != 0xFFFF0000u) ok = 0;
      if (get_raw(dst, 3, 2, 4) != 0xFFFF0000u) ok = 0;  // nearest dup
      if (get_raw(dst, 4, 2, 4) != 0xFF00FF00u) ok = 0;
      if (get_raw(dst, 5, 5, 4) != 0xFFFFFFFFu) ok = 0;
      if (get_raw(dst, 2, 5, 4) != 0xFF0000FFu) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFF111111u) ok = 0;  // outside untouched
      if (get_raw(dst, 6, 6, 4) != 0xFF111111u) ok = 0;
      // mirror L/R via DDBLT_DDFX + DDBLTFX_MIRRORLEFTRIGHT
      u8 fx[128];
      make_fx(fx, 0x2u, 0, 0, 0, 0);
      i32 dr2[4] = {0, 0, 4, 1};
      i32 sr2[4] = {1, 1, 3, 2};
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      if (blt(dst, dr2, src, sr2, 0x800u, fx) != 0) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFF00FF00u) ok = 0;  // green first now
      if (get_raw(dst, 3, 0, 4) != 0xFFFF0000u) ok = 0;
      // mirror U/D
      make_fx(fx, 0x4u, 0, 0, 0, 0);
      i32 dr3[4] = {0, 0, 1, 4};
      i32 sr3[4] = {1, 1, 2, 3};
      if (blt(dst, dr3, src, sr3, 0x800u, fx) != 0) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFF0000FFu) ok = 0;  // blue first now
      if (get_raw(dst, 0, 3, 4) != 0xFFFF0000u) ok = 0;
      // invalid rect named
      i32 bad[4] = {4, 4, 4, 8};
      if (blt(dst, bad, src, 0, 0, 0) != 0x80070057u) ok = 0;
    }
    if (src) rel(src);
    if (dst) rel(dst);
    if (ok) bits |= 0x400000u;
  }

  // 24. Colorkey: stored keys, overrides, BltFast keys.
  if (dd) {
    u8 d2[120];
    void* src = 0;
    void* dst = 0;
    u32 ok = 1;
    make_desc(d2, 4, 4, 0x800u, 0);
    if (create_surf(dd, d2, &src) != 0 || !src) ok = 0;
    if (create_surf(dd, d2, &dst) != 0 || !dst) ok = 0;
    if (ok) {
      u32 ck[2] = {0, 0};
      if (get_ck(src, 0x8u, ck) != 0x88760190u) ok = 0;  // not set yet
      if (set_ck(src, 0x8u, 0xFFFF00FFu, 0xFFFF00FFu) != 0) ok = 0;
      if (get_ck(src, 0x8u, ck) != 0 || ck[0] != 0xFFFF00FFu ||
          ck[1] != 0xFFFF00FFu)
        ok = 0;  // round-trip
      fill_raw(src, 4, 4, 4, 0xFFFF00FFu);       // magenta = transparent
      put_raw(src, 1, 1, 4, 0xFF00FF00u);        // green sprite pixel
      fill_raw(dst, 4, 4, 4, 0xFF0000FFu);       // blue background
      if (blt(dst, 0, src, 0, 0x8000u, 0) != 0) ok = 0;  // DDBLT_KEYSRC
      if (get_raw(dst, 0, 0, 4) != 0xFF0000FFu) ok = 0;  // key skipped
      if (get_raw(dst, 1, 1, 4) != 0xFF00FF00u) ok = 0;
      // fx override: key on green instead of stored magenta
      u8 fx[128];
      make_fx(fx, 0, 0, 0, 0, 0xFF00FF00u);
      fill_raw(dst, 4, 4, 4, 0xFF0000FFu);
      if (blt(dst, 0, src, 0, 0x10000u, fx) != 0) ok = 0;  // KEYSRCOVERRIDE
      if (get_raw(dst, 0, 0, 4) != 0xFFFF00FFu) ok = 0;    // magenta copied
      if (get_raw(dst, 1, 1, 4) != 0xFF0000FFu) ok = 0;    // green keyed out
      // KEYDEST: only write where dst == blue
      if (set_ck(dst, 0x2u, 0xFF0000FFu, 0xFF0000FFu) != 0) ok = 0;
      fill_raw(src, 4, 4, 4, 0xFFFFFFFFu);
      if (blt(dst, 0, src, 0, 0x2000u, 0) != 0) ok = 0;  // DDBLT_KEYDEST
      // (1,1) held blue after override test, so KEYDEST writes white;
      // (0,0) held magenta, so it must stay magenta.
      if (get_raw(dst, 1, 1, 4) != 0xFFFFFFFFu) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFFFF00FFu) ok = 0;
      // BltFast SRCCOLORKEY + DESTCOLORKEY
      fill_raw(src, 4, 4, 4, 0xFFFF00FFu);
      put_raw(src, 0, 0, 4, 0xFF00FF00u);
      fill_raw(dst, 4, 4, 4, 0xFF0000FFu);
      if (bltfast(dst, 0, 0, src, 0, 0x1u) != 0) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFF00FF00u) ok = 0;
      if (get_raw(dst, 1, 1, 4) != 0xFF0000FFu) ok = 0;
      fill_raw(src, 4, 4, 4, 0xFFFFFFFFu);
      if (bltfast(dst, 0, 0, src, 0, 0x2u) != 0) ok = 0;  // DESTCOLORKEY
      if (get_raw(dst, 1, 1, 4) != 0xFFFFFFFFu) ok = 0;   // was blue
      if (get_raw(dst, 0, 0, 4) != 0xFF00FF00u) ok = 0;   // was green, kept
    }
    if (src) rel(src);
    if (dst) rel(dst);
    if (ok) bits |= 0x800000u;
  }

  // 25. COLORFILL rect + ABI offsets; unsupported named, no write.
  if (dd) {
    u8 d2[120];
    void* dst = 0;
    void* src = 0;
    u32 ok = 1;
    make_desc(d2, 8, 8, 0x800u, 0);
    if (create_surf(dd, d2, &dst) != 0 || !dst) ok = 0;
    if (create_surf(dd, d2, &src) != 0 || !src) ok = 0;
    if (ok) {
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      u8 fx[128];
      make_fx(fx, 0, 0, 0xFF00FF00u, 0, 0);
      i32 dr[4] = {2, 3, 5, 6};
      if (blt(dst, dr, 0, 0, 0x400u, fx) != 0) ok = 0;  // COLORFILL x64 fx
      if (get_raw(dst, 2, 3, 4) != 0xFF00FF00u) ok = 0;
      if (get_raw(dst, 4, 5, 4) != 0xFF00FF00u) ok = 0;
      if (get_raw(dst, 1, 3, 4) != 0xFF111111u) ok = 0;  // outside rect
      if (get_raw(dst, 5, 5, 4) != 0xFF111111u) ok = 0;
      // x86 DDBLTFX (dwSize=100, dwFillColor at +80)
      u8 fx86[100];
      for (u32 i = 0; i < 100; ++i) fx86[i] = 0;
      *(u32*)(fx86 + 0) = 100;
      *(u32*)(fx86 + 80) = 0xFFFF0000u;
      i32 dr86[4] = {0, 0, 1, 1};
      if (blt(dst, dr86, 0, 0, 0x400u, fx86) != 0) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFFFF0000u) ok = 0;
      // unsupported ROP (PATCOPY) named, dst untouched
      fill_raw(src, 8, 8, 4, 0xFFFFFFFFu);
      make_fx(fx, 0, 0x00F00021u, 0, 0, 0);
      if (blt(dst, 0, src, 0, 0x20000u, fx) != 0x80004025u) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFFFF0000u) ok = 0;
      // SRCCOPY ROP is real
      make_fx(fx, 0, 0x00CC0020u, 0, 0, 0);
      if (blt(dst, 0, src, 0, 0x20000u, fx) != 0) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFFFFFFFFu) ok = 0;
      // alpha flag named
      if (blt(dst, 0, src, 0, 0x20u, fx) != 0x80004025u) ok = 0;
      // BltFast unknown flag named
      if (bltfast(dst, 0, 0, src, 0, 0x400u) != 0x80004025u) ok = 0;
    }
    if (src) rel(src);
    if (dst) rel(dst);
    if (ok) bits |= 0x1000000u;
  }

  // 26. Format conversion both directions.
  if (dd) {
    u8 d2[120];
    void* dst32 = 0;
    u32 ok = 1;
    make_desc(d2, 4, 4, 0x800u, 0);
    if (create_surf(dd, d2, &dst32) != 0 || !dst32) ok = 0;
    void* s565 = 0;
    make_desc_fmt(d2, 4, 4, 0x800u, 16, 0xF800, 0x07E0, 0x001F);
    if (create_surf(dd, d2, &s565) != 0 || !s565) ok = 0;
    void* s555 = 0;
    make_desc_fmt(d2, 4, 4, 0x800u, 16, 0x7C00, 0x03E0, 0x001F);
    if (create_surf(dd, d2, &s555) != 0 || !s555) ok = 0;
    void* s24 = 0;
    make_desc_fmt(d2, 4, 4, 0x800u, 24, 0xFF0000, 0xFF00, 0xFF);
    if (create_surf(dd, d2, &s24) != 0 || !s24) ok = 0;
    if (ok) {
      u32 pfd[8];
      for (u32 i = 0; i < 8; ++i) pfd[i] = 0;
      if (((u32 GSTD (*)(void*, void*))vmethod(s555, 21))(s555, pfd) != 0 ||
          pfd[3] != 16 || pfd[4] != 0x7C00 || pfd[5] != 0x03E0)
        ok = 0;  // 555 masks round-trip, not assumed 565
      for (u32 i = 0; i < 8; ++i) pfd[i] = 0;
      if (((u32 GSTD (*)(void*, void*))vmethod(s24, 21))(s24, pfd) != 0 ||
          pfd[3] != 24)
        ok = 0;
      fill_raw(s565, 4, 4, 2, 0xF800u);  // 565 red
      if (blt(dst32, 0, s565, 0, 0, 0) != 0) ok = 0;
      if (get_raw(dst32, 0, 0, 4) != 0xFFFF0000u) ok = 0;
      fill_raw(s555, 4, 4, 2, 0x03E0u);  // 555 green
      if (blt(dst32, 0, s555, 0, 0, 0) != 0) ok = 0;
      if (get_raw(dst32, 0, 0, 4) != 0xFF00FF00u) ok = 0;
      fill_raw(s24, 4, 4, 3, 0x0000FFu);  // 24bpp blue (B,G,R bytes)
      if (blt(dst32, 0, s24, 0, 0, 0) != 0) ok = 0;
      if (get_raw(dst32, 0, 0, 4) != 0xFF0000FFu) ok = 0;
      // 32 -> 565 / 24 encode
      fill_raw(dst32, 4, 4, 4, 0xFF00FF00u);
      if (blt(s565, 0, dst32, 0, 0, 0) != 0) ok = 0;
      if (get_raw(s565, 0, 0, 2) != 0x07E0u) ok = 0;
      if (blt(s24, 0, dst32, 0, 0, 0) != 0) ok = 0;
      if (get_raw(s24, 0, 0, 3) != 0x00FF00u) ok = 0;
      // 8bpp palette -> 32, and 32 -> 8bpp nearest palette entry
      u8 entries[256 * 4];
      for (u32 i = 0; i < 256 * 4; ++i) entries[i] = 0;
      entries[5 * 4 + 0] = 255;  // index 5 = red
      void* pal5 = 0;
      if (create_pal(dd, 0x4u | 0x40u, entries, &pal5) != 0 || !pal5) ok = 0;
      void* s8 = 0;
      make_desc8(d2, 4, 4, 0x800u, 0);
      if (create_surf(dd, d2, &s8) != 0 || !s8) ok = 0;
      if (ok && s8 && pal5) {
        if (set_pal(s8, pal5) != 0) ok = 0;
        fill_raw(s8, 4, 4, 1, 5);
        if (blt(dst32, 0, s8, 0, 0, 0) != 0) ok = 0;
        if (get_raw(dst32, 0, 0, 4) != 0xFFFF0000u) ok = 0;
        fill_raw(s8, 4, 4, 1, 0);
        fill_raw(dst32, 4, 4, 4, 0xFFFF0000u);
        if (blt(s8, 0, dst32, 0, 0, 0) != 0) ok = 0;
        if (get_raw(s8, 0, 0, 1) != 5) ok = 0;  // exact palette match
      }
      if (s8) rel(s8);
      if (pal5) rel(pal5);
    }
    if (s565) rel(s565);
    if (s555) rel(s555);
    if (s24) rel(s24);
    if (dst32) rel(dst32);
    if (ok) bits |= 0x2000000u;
  }

  // 27. Clipper cliplist intersection + truthful caps.
  if (dd) {
    u8 d2[120];
    void* dst = 0;
    void* src = 0;
    void* clip = 0;
    u32 ok = 1;
    make_desc(d2, 8, 8, 0x800u, 0);
    if (create_surf(dd, d2, &dst) != 0 || !dst) ok = 0;
    if (create_surf(dd, d2, &src) != 0 || !src) ok = 0;
    if (((u32 GSTD (*)(void*, u32, void**, void*))vmethod(dd, 4))(dd, 0,
            &clip, 0) != 0 || !clip)
      ok = 0;
    if (ok) {
      // RGNDATA: one rect (2,2,6,6)
      u32 rgn[12] = {32, 1, 1, 16, 2, 2, 6, 6, 2, 2, 6, 6};
      if (((u32 GSTD (*)(void*, const void*, u32))vmethod(clip, 7))(clip, rgn,
                                                                    0) != 0)
        ok = 0;
      if (((u32 GSTD (*)(void*, void*))vmethod(dst, 28))(dst, clip) != 0)
        ok = 0;  // SetClipper slot 28
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      fill_raw(src, 8, 8, 4, 0xFFFFFFFFu);
      if (blt(dst, 0, src, 0, 0, 0) != 0) ok = 0;
      if (get_raw(dst, 2, 2, 4) != 0xFFFFFFFFu) ok = 0;   // inside clip
      if (get_raw(dst, 5, 5, 4) != 0xFFFFFFFFu) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFF111111u) ok = 0;   // outside kept
      if (get_raw(dst, 6, 6, 4) != 0xFF111111u) ok = 0;
      // COLORFILL clipped too
      u8 fx[128];
      make_fx(fx, 0, 0, 0xFFFF0000u, 0, 0);
      if (blt(dst, 0, 0, 0, 0x400u, fx) != 0) ok = 0;
      if (get_raw(dst, 3, 3, 4) != 0xFFFF0000u) ok = 0;
      if (get_raw(dst, 7, 7, 4) != 0xFF111111u) ok = 0;
      // BltFast clipped too
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      if (bltfast(dst, 0, 0, src, 0, 0) != 0) ok = 0;
      if (get_raw(dst, 4, 4, 4) != 0xFFFFFFFFu) ok = 0;
      if (get_raw(dst, 1, 1, 4) != 0xFF111111u) ok = 0;
      // caps: BLTSTRETCH|CANCLIP|COLORKEY|GDI set (GetDC real)
      u32 caps[64];
      for (u32 i = 0; i < 64; ++i) caps[i] = 0;
      caps[0] = 256;
      if (((u32 GSTD (*)(void*, void*, void*))vmethod(dd, 11))(dd, caps, 0) !=
              0 ||
          !(caps[1] & 0x200u) || !(caps[1] & 0x10000000u) ||
          !(caps[1] & 0x400000u) || !(caps[1] & 0x400u))
        ok = 0;
    }
    if (clip) rel(clip);
    if (src) rel(src);
    if (dst) rel(dst);
    if (ok) bits |= 0x4000000u;
  }

  // 28. Negative/partial clipping + same-surface overlap.
  if (dd) {
    u8 d2[120];
    void* dst = 0;
    void* src = 0;
    u32 ok = 1;
    make_desc(d2, 8, 8, 0x800u, 0);
    if (create_surf(dd, d2, &dst) != 0 || !dst) ok = 0;
    make_desc(d2, 4, 4, 0x800u, 0);
    if (create_surf(dd, d2, &src) != 0 || !src) ok = 0;
    if (ok) {
      fill_raw(src, 4, 4, 4, 0xFF00FF00u);
      put_raw(src, 2, 2, 4, 0xFFFF0000u);
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      // BltFast at (-2,-2): only src (2..4,2..4) lands at dst (0..2,0..2)
      if (bltfast(dst, -2, -2, src, 0, 0) != 0) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFFFF0000u) ok = 0;
      if (get_raw(dst, 1, 1, 4) != 0xFF00FF00u) ok = 0;
      if (get_raw(dst, 2, 2, 4) != 0xFF111111u) ok = 0;
      // Blt dst rect hanging off the left edge, stretch mapping anchored
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      fill_raw(src, 4, 4, 4, 0xFF0000FFu);
      put_raw(src, 0, 0, 4, 0xFFFF0000u);
      i32 dr[4] = {-4, 0, 4, 4};   // 8 wide -> src 4 wide, 2x stretch
      i32 sr[4] = {0, 0, 4, 4};
      if (blt(dst, dr, src, sr, 0, 0) != 0) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFF0000FFu) ok = 0;  // maps to src x=2
      // src rect partially outside source: outside samples skipped
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      i32 dr2[4] = {0, 0, 8, 4};
      i32 sr2[4] = {2, 0, 10, 4};
      if (blt(dst, dr2, src, sr2, 0, 0) != 0) ok = 0;
      if (get_raw(dst, 0, 0, 4) != 0xFF0000FFu) ok = 0;  // src x=2 blue
      if (get_raw(dst, 7, 0, 4) != 0xFF111111u) ok = 0;  // src x=9: skipped
      // same-surface overlapping scroll right by 1: no smear
      fill_raw(dst, 8, 8, 4, 0xFF111111u);
      put_raw(dst, 0, 0, 4, 0xFFFF0000u);
      put_raw(dst, 1, 0, 4, 0xFF00FF00u);
      i32 dr3[4] = {1, 0, 8, 1};
      i32 sr3[4] = {0, 0, 7, 1};
      if (blt(dst, dr3, dst, sr3, 0, 0) != 0) ok = 0;
      if (get_raw(dst, 1, 0, 4) != 0xFFFF0000u) ok = 0;
      if (get_raw(dst, 2, 0, 4) != 0xFF00FF00u) ok = 0;
      if (get_raw(dst, 3, 0, 4) != 0xFF111111u) ok = 0;  // not smeared green
    }
    if (src) rel(src);
    if (dst) rel(dst);
    if (ok) bits |= 0x8000000u;
  }


  // 29. Desc ABI: dwSize-keyed layouts 108/116/120/124/136 for
  // CreateSurface/GetSurfaceDesc/Lock/GetDisplayMode; unknown dwSize
  // named DDERR_INVALIDPARAMS and a bad Lock leaves the surface usable.
  if (dd) {
    static const u32 k_sizes[5] = {108, 116, 120, 124, 136};
    u32 ok = 1;
    for (u32 si = 0; si < 5; ++si) {
      const u32 size = k_sizes[si];
      u8 desc[136];
      void* surf = 0;
      make_desc_sized(desc, size, 16, 8, 0x800u);  // SYSTEMMEMORY
      if (create_surf(dd, desc, &surf) != 0 || !surf) { ok = 0; continue; }
      u8 sd[136];
      for (u32 i = 0; i < 136; ++i) sd[i] = 0xA5;
      *(u32*)(sd + 0) = size;
      if (((u32 GSTD (*)(void*, void*))vmethod(surf, 22))(surf, sd) != 0)
        ok = 0;
      if (*(u32*)(sd + 8) != 8 || *(u32*)(sd + 12) != 16 ||
          *(u32*)(sd + 16) != 64)
        ok = 0;
      if (*(u32*)(sd + pf_off_for(size) + 12) != 32) ok = 0;
      if (*(u32*)(sd + caps_off_for(size)) != 0x800u) ok = 0;
      if (*(u32*)(sd + 32) != 0) ok = 0;  // dwReserved zero-filled
      if (size >= 120 && *(u32*)(sd + caps_off_for(size) + 4) != 0) ok = 0;
      for (u32 i = 0; i < 136; ++i) sd[i] = 0xA5;
      *(u32*)(sd + 0) = size;
      if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(surf, 25))(
              surf, 0, sd, 0, 0) != 0)
        ok = 0;
      u8* px = *(u8**)(sd + lp_off_for(size));
      if (!px || !(*(u32*)(sd + 4) & 0x800u)) ok = 0;  // DDSD_LPSURFACE
      if (px) *(u32*)px = 0xFFABCDEFu;
      if (((u32 GSTD (*)(void*, void*))vmethod(surf, 32))(surf, 0) != 0)
        ok = 0;
      u8 dm[136];
      for (u32 i = 0; i < 136; ++i) dm[i] = 0xA5;
      *(u32*)(dm + 0) = size;
      if (((u32 GSTD (*)(void*, void*))vmethod(dd, 12))(dd, dm) != 0) ok = 0;
      if (*(u32*)(dm + 12) == 0 || *(u32*)(dm + 16) != *(u32*)(dm + 12) * 4 ||
          *(u32*)(dm + 24) != 60 ||
          *(u32*)(dm + pf_off_for(size) + 12) != 32 ||
          *(u32*)(dm + caps_off_for(size)) != 0x200u)
        ok = 0;
      rel(surf);
    }
    // unknown dwSize: named everywhere, no guessed offsets
    {
      u8 desc[136];
      void* surf = (void*)(u64)0x1;
      make_desc_sized(desc, 136, 16, 8, 0x800u);
      *(u32*)(desc + 0) = 999;
      if (create_surf(dd, desc, &surf) != 0x80070057u || surf) ok = 0;
      make_desc_sized(desc, 136, 16, 8, 0x800u);
      if (create_surf(dd, desc, &surf) != 0 || !surf) ok = 0;
      if (surf) {
        u8 sd[136];
        for (u32 i = 0; i < 136; ++i) sd[i] = 0;
        *(u32*)(sd + 0) = 999;
        if (((u32 GSTD (*)(void*, void*))vmethod(surf, 22))(surf, sd) !=
            0x80070057u)
          ok = 0;
        if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(surf, 25))(
                surf, 0, sd, 0, 0) != 0x80070057u)
          ok = 0;
        // bad Lock did not take the lock: a valid Lock still works
        *(u32*)(sd + 0) = 136;
        if (((u32 GSTD (*)(void*, void*, void*, u32, void*))vmethod(surf, 25))(
                surf, 0, sd, 0, 0) != 0)
          ok = 0;
        if (((u32 GSTD (*)(void*, void*))vmethod(surf, 32))(surf, 0) != 0)
          ok = 0;
        if (((u32 GSTD (*)(void*, void*))vmethod(dd, 12))(dd, sd) != 0)
          ok = 0;
        *(u32*)(sd + 0) = 999;
        if (((u32 GSTD (*)(void*, void*))vmethod(dd, 12))(dd, sd) !=
            0x80070057u)
          ok = 0;
        rel(surf);
      }
    }
    if (ok) bits |= 0x10000000u;
  }

  // 30. Enumeration callbacks + caps zero-fill + vidmem signature +
  // device identifier offsets.
  if (dd) {
    u32 ok = 1;
    g_mode_count = g_mode_ctx_ok = g_mode_saw_lo = g_mode_saw_hi = 0;
    if (((u32 GSTD (*)(void*, u32, void*, void*, void*))vmethod(dd, 8))(
            dd, 1, 0, (void*)(u64)0x1234, (void*)mode_cb) != 0)
      ok = 0;
    if (g_mode_count != 14 || !g_mode_ctx_ok || !g_mode_saw_lo ||
        !g_mode_saw_hi)
      ok = 0;
    // filter desc (136) for 1024x768: exactly the 16+32bpp pair
    {
      u8 f[136];
      make_desc_sized(f, 136, 1024, 768, 0);
      *(u32*)(f + 4) = 0x00000006u;  // DDSD_HEIGHT|WIDTH
      g_mode_count = 0;
      if (((u32 GSTD (*)(void*, u32, void*, void*, void*))vmethod(dd, 8))(
              dd, 1, f, (void*)(u64)0x1234, (void*)mode_cb) != 0)
        ok = 0;
      if (g_mode_count != 2) ok = 0;
    }
    g_cancel_count = 0;
    if (((u32 GSTD (*)(void*, u32, void*, void*, void*))vmethod(dd, 8))(
            dd, 1, 0, 0, (void*)mode_cancel_cb) != 0)
      ok = 0;
    if (g_cancel_count != 1) ok = 0;
    if (((u32 GSTD (*)(void*, u32, void*, void*, void*))vmethod(dd, 8))(
            dd, 1, 0, 0, 0) != 0x80070057u)
      ok = 0;
    g_enum_count = g_enum_ok = 0;
    if (DirectDrawEnumerateA((void*)device_cb, (void*)(u64)0x5678) != 0)
      ok = 0;
    if (g_enum_count != 1 || !g_enum_ok) ok = 0;
    // GetCaps zero-fills the whole DDCAPS (driver + HEL)
    {
      u32 caps[64], hel[64];
      for (u32 i = 0; i < 64; ++i) caps[i] = hel[i] = 0xA5A5A5A5u;
      caps[0] = hel[0] = 256;
      if (((u32 GSTD (*)(void*, void*, void*))vmethod(dd, 11))(dd, caps, hel) !=
          0)
        ok = 0;
      if (caps[0] != 256 || !(caps[1] & 0x40u) || !(caps[1] & 0x400u) ||
          caps[2] != 0x80u || caps[6] == 0)
        ok = 0;
      // claimed fields (slice 5): CKeyCaps/FXCaps/PalCaps/
      // AlphaOverlayConst/MaxVisibleOverlays/ddsCaps; curr visible 0
      if (!caps[3] || !caps[4] || caps[11] != 0x800u || caps[17] < 16 ||
          caps[18] != 0 || !caps[33])
        ok = 0;
      for (u32 i = 3; i < 64; ++i)
        if (i != 3 && i != 4 && i != 6 && i != 11 && i != 17 && i != 33 &&
            caps[i] != 0)
          ok = 0;
      if (hel[0] != 256) ok = 0;
      for (u32 i = 1; i < 64; ++i)
        if (hel[i] != 0) ok = 0;
    }
    // GetAvailableVidMem(caps,total,free): caps untouched, accounting
    // total (not invented MB), pure-vidmem query 0/0
    {
      u32 capstruct[4] = {0x800u, 0, 0, 0};  // DDSCAPS_SYSTEMMEMORY
      u32 total = 0xDEADBEEFu, free_ = 0xDEADBEEFu;
      if (((u32 GSTD (*)(void*, void*, u32*, u32*))vmethod(dd, 23))(
              dd, capstruct, &total, &free_) != 0)
        ok = 0;
      if (capstruct[0] != 0x800u || total == 0 || total >= 64u * 1024 * 1024 ||
          free_ != 0)
        ok = 0;
      capstruct[0] = 0x4000u;  // DDSCAPS_VIDEOMEMORY
      total = free_ = 0xDEADBEEFu;
      if (((u32 GSTD (*)(void*, void*, u32*, u32*))vmethod(dd, 23))(
              dd, capstruct, &total, &free_) != 0)
        ok = 0;
      if (total != 0 || free_ != 0) ok = 0;
    }
    // GetDeviceIdentifier: strings at +0/+512, vendor id zero at +1032
    {
      u8 id[1068];
      for (u32 i = 0; i < 1068; ++i) id[i] = 0xA5;
      if (((u32 GSTD (*)(void*, void*, u32))vmethod(dd, 27))(dd, id, 0) != 0)
        ok = 0;
      if (id[0] != 't' || id[18] != 0 || id[512] != 'T' ||
          *(u32*)(id + 1032) != 0 || *(u32*)(id + 1036) != 0 ||
          *(u32*)(id + 1064) != 0)
        ok = 0;
    }
    // surface GetCaps: DDSCAPS2 caps2/3/4 zero, not guest garbage
    {
      u8 desc[136];
      void* surf = 0;
      make_desc_sized(desc, 136, 8, 8, 0x800u);
      if (create_surf(dd, desc, &surf) != 0 || !surf) ok = 0;
      if (surf) {
        u32 sc[4] = {0xA5A5A5A5u, 0xA5A5A5A5u, 0xA5A5A5A5u, 0xA5A5A5A5u};
        if (((u32 GSTD (*)(void*, void*))vmethod(surf, 14))(surf, sc) != 0)
          ok = 0;
        if (sc[0] != 0x800u || sc[1] || sc[2] || sc[3]) ok = 0;
        rel(surf);
      }
    }
    if (ok) bits |= 0x20000000u;
  }

  if (back) rel(back);
  return bits;
}
