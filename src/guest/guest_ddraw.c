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
//   0x4000 DDERR codes (NOPALETTEATTACHED/COLORKEYNOTSET/NODC/NOTFOUND)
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
// Phase 2 (entry arg a==1, host hooks removed): flip chain created,
// Flip and primary Unlock return DDERR_NODIRECTDRAWSUPPORT and the
// failed Flip does not rotate. Bits 0x1/0x2/0x4/0x8/0x10.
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
static const u8 iid_gamma[16] = {0x3E,0x1C,0xC1,0x69,0x4B,0x46,0xD1,0x11,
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
  void* out = (void*)0x1;
  if (qi(prim, iid_gamma, &out) == 0x80004002u && !out) bits |= 0x10u;
  return bits;
}

u32 GSTD guest_ddraw_main(u64 a, u64 b, u64 c) {
  (void)b; (void)c;
  if (a == 1) return guest_ddraw_nohost();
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
    out = (void*)0x1;
    if (qi(prim, iid_gamma, &out) != 0x80004002u || out) ok = 0;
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
    void* hdc = (void*)0x1;
    if (((u32 GSTD (*)(void*, void**))vmethod(prim, 17))(prim, &hdc) !=
            0x8876024Au || hdc) ok = 0;  // GetDC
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

  if (back) rel(back);
  return bits;
}
