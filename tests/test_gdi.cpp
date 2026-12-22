// tiramisu/tests/test_gdi.cpp
// The gdi32 bridge: a freestanding guest creates a font, selects it into
// a user32 DC, deletes it; the host verifies the record lifecycle through
// the shared log and the guest's return bits.
//
// Sprint 1A (GDI boot path): with no guest exe argument the test resolves
// the boot-path surface straight through the module table and drives it
// from the host via TRT_STDCALL (ms_abi) function pointers — the same
// handlers a game's gdi32! imports bind to.
#include "../src/trt/trt.h"
#include "../src/trt/gdi_font8x16.h"
#include "../src/trt/gdi_raster.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_gdi(void);
}

namespace {

char g_log[256][256];
int g_log_count = 0;
bool log_contains(const char* needle) {
  for (int i = 0; i < g_log_count; ++i)
    if (strstr(g_log[i], needle)) return true;
  return false;
}
int log_count_of(const char* needle) {
  int n = 0;
  for (int i = 0; i < g_log_count; ++i)
    if (strstr(g_log[i], needle)) ++n;
  return n;
}

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
    // ASan's shadow gap swallows the guest's usual preferred bases
    // (0x140000000 is INSIDE it — measured "unknown-crash" false positives):
    // under sanitizers, let the kernel pick and let the loader relocate.
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && \
    (defined(__clang__) && __has_feature(address_sanitizer)))
    const uintptr_t gap_lo = 0x00008fff7000ull, gap_hi = 0x02008fff6fffull;
    if (preferred_base >= gap_lo && preferred_base <= gap_hi) preferred_base = 0;
#endif
    if (preferred_base)
      p = mmap((void*)(uintptr_t)preferred_base, bytes, PROT_READ | PROT_WRITE,
               MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 16) {
    g_extents[g_extent_count].base = p;
    g_extents[g_extent_count].len = bytes;
    ++g_extent_count;
  }
  return p;
}
int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}
void linux_release(void* base, size_t) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
}
void linux_log(const char* line) {
  printf("  [trt] %s\n", line);
  if (g_log_count < 256)
    snprintf(g_log[g_log_count++], sizeof(g_log[0]), "%s", line);
}

u8* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* buf = (u8*)malloc((size_t)n);
  const size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  *size = got;
  return buf;
}

u64 win64_call(void* fn, u64 a, u64 b, u64 c) {
  u64 args[3] = {a, b, c};
  u64 ret;
  asm volatile(
    "movq %[a0], %%rcx\n"
    "movq %[a1], %%rdx\n"
    "movq %[a2], %%r8\n"
    "subq $48, %%rsp\n"
    "call *%[fn]\n"
    "addq $48, %%rsp\n"
    : "=a"(ret)
    : [a0] "m"(args[0]), [a1] "m"(args[1]), [a2] "m"(args[2]),
      [fn] "r"(fn)
    : "rcx", "rdx", "r8", "r9", "r10", "r11",
      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "memory", "cc");
  return ret;
}

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

// Sprint 1A boot-path surface. Typedefs MUST carry TRT_STDCALL
// (ms_abi, src/trt/pe.h): a SysV call through one of these pointers
// enters the Win64 ABI exactly like the win64_call trampoline.
typedef void* (TRT_STDCALL* fn_getdc)(void*);
typedef int (TRT_STDCALL* fn_releasedc)(void*, void*);
typedef void* (TRT_STDCALL* fn_ccdc)(void*);
typedef void* (TRT_STDCALL* fn_ccbmp)(void*, int, int);
typedef void* (TRT_STDCALL* fn_stock)(int);
typedef void* (TRT_STDCALL* fn_select)(void*, void*);
typedef int (TRT_STDCALL* fn_delobj)(void*);
typedef int (TRT_STDCALL* fn_delete_dc)(void*);
typedef int (TRT_STDCALL* fn_blt9)(void*, int, int, int, int, void*, int, int,
                                   u32);
typedef int (TRT_STDCALL* fn_sblt)(void*, int, int, int, int, void*, int, int,
                                   int, int, u32);
typedef int (TRT_STDCALL* fn_caps)(void*, int);
typedef int (TRT_STDCALL* fn_setstretch)(void*, int);
typedef int (TRT_STDCALL* fn_getstretch)(void*);

void* resolve_gdi(const char* name) {
  return trt_resolve_module(nullptr, "gdi32.dll", name, 0);
}
void* resolve_user32(const char* name) {
  return trt_resolve_module(nullptr, "user32.dll", name, 0);
}
void* resolve_gdiplus(const char* name) {
  return trt_resolve_module(nullptr, "gdiplus.dll", name, 0);
}
void* resolve_msimg32(const char* name) {
  return trt_resolve_module(nullptr, "msimg32.dll", name, 0);
}

}  // namespace

int main(int argc, char** argv) {
  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_gdi();

  printf("tiramisu gdi32 bridge test\n");

  CHECK(trt_module_route("gdi32.dll") == TRT_ROUTE_BUILTIN,
        "gdi32.dll routes BUILTIN (no fake SYSTEM bind)");
  CHECK(trt_module_route("user32.dll") == TRT_ROUTE_BUILTIN,
        "user32.dll routes BUILTIN (shared DC space)");

  // ---- D3DKMT adapter queries (honest stubs, host-direct) ------------------
  {
    using Dkmt_t = i32(TRT_GUEST_ABI*)(void*);
    auto pOpen = (Dkmt_t)trt_resolve_module(nullptr, "gdi32.dll",
                                            "D3DKMTOpenAdapterFromLuid", 0);
    auto pClose = (Dkmt_t)trt_resolve_module(nullptr, "gdi32.dll",
                                             "D3DKMTCloseAdapter", 0);
    auto pQuery = (Dkmt_t)trt_resolve_module(nullptr, "gdi32.dll",
                                             "D3DKMTQueryAdapterInfo", 0);
    auto pEnum = (Dkmt_t)trt_resolve_module(nullptr, "gdi32.dll",
                                            "D3DKMTEnumAdapters", 0);
    CHECK(pOpen && pClose && pQuery && pEnum,
          "gdi32 exports the D3DKMT adapter-query surface");

    // D3DKMT_OPENADAPTERFROMLUID { LUID(8); ULONG hAdapter; }
    struct { u32 lo, hi, h; } oa{0x1337u, 0, 0u};
    CHECK(pOpen && pOpen(&oa) == 0 && oa.h == 0x44584B31u,
          "D3DKMTOpenAdapterFromLuid -> STATUS_SUCCESS + synthetic hAdapter");

    // D3DKMT_QUERYADAPTERINFO { ULONG hAdapter; ULONG Type; void* d; u32 n; }
    struct { u32 h, type; void* d; u32 n; } qa{0x44584B31u, 35u, nullptr, 0u};
    CHECK(pQuery && pQuery(&qa) == (i32)0xC0000002u,
          "D3DKMTQueryAdapterInfo -> STATUS_NOT_IMPLEMENTED (fail-visible)");

    // D3DKMT_ENUMADAPTERS { UINT NumAdapters; D3DKMT_ADAPTERINFO Adapters[16]; }
    u8 ea[8 + 16 * 24] = {};
    CHECK(pEnum && pEnum(ea) == 0 && *(u32*)ea == 1u &&
              *(u32*)(ea + 8 + 8) == 0x1337u,
          "D3DKMTEnumAdapters -> 1 Xbox APU adapter with the bridge LUID");

    struct { u32 h; } ca{0x44584B31u};
    CHECK(pClose && pClose(&ca) == 0, "D3DKMTCloseAdapter -> STATUS_SUCCESS");
  }

  // ---- guest-PE flow (existing coverage; needs a guest exe argument) ----
  if (argc >= 2) {
    size_t size = 0;
    u8* file = read_file(argv[1], &size);
    if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

    trt_resolver rs;
    trt_resolver_default(&rs);
    trt_image* img = nullptr;
    const int rc = trt_map_pe(&be, &rs, file, size, &img);
    CHECK(rc == TRT_OK, "guest PE maps (gdi32 + user32 GetDC bound)");
    if (rc != TRT_OK || !img) {
      printf("  map failed: %s (%s)\n", trt_errstr(rc),
             img ? img->last_detail : "no image");
      free(file);
      printf("RESULT: %d FAIL\n", failures ? failures : 1);
      return 1;
    }
    CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

    const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
    printf("  guest returned 0x%llx (want 0xff)\n", (unsigned long long)ret);

    CHECK((ret & 0x01u) != 0, "GetDC handed out a real DC record");
    CHECK((ret & 0x02u) != 0, "CreateFontIndirectW returned a handle");
    CHECK((ret & 0x04u) != 0, "SelectObject recorded per-DC state");
    CHECK((ret & 0x08u) != 0, "DeleteObject freed the record (select-after fails)");
    CHECK((ret & 0x10u) != 0, "GetStockObject is stable");
    CHECK((ret & 0x20u) != 0, "stock object selected; ReleaseDC released");
    CHECK((ret & 0x40u) != 0, "garbage DC -> SelectObject NULL (fail-visible)");
    CHECK((ret & 0x80u) != 0, "SetBkMode/SetTextColor/SetBkColor recorded");

    // host-side lifecycle evidence in the log
    CHECK(log_contains("gdi32: CreateFontIndirectW h=") &&
              log_contains("lfHeight=-24"),
          "log names the created font with its lfHeight");
    CHECK(log_count_of("gdi32: DeleteObject") == 1,
          "exactly one DeleteObject (the freed font)");
    CHECK(log_contains("not a user32 DC -> NULL"),
          "the garbage-DC select was named");
    CHECK(log_contains("user32: GetDC") == false,  // GetDC itself is silent-ok
          "no misleading GetDC failure noise");

    trt_unmap(&be, img);
    free(file);
  } else {
    printf("  (no guest exe: module-table surface only)\n");
  }

  // ---- Sprint 1A: gdi32 boot path resolved through the module table ----
  CHECK(resolve_gdi("GetDC") != nullptr,
        "gdi32!GetDC resolves (shared user32 handler)");
  CHECK(resolve_gdi("ReleaseDC") != nullptr,
        "gdi32!ReleaseDC resolves (shared user32 handler)");
  CHECK(resolve_gdi("BitBlt") != nullptr, "gdi32!BitBlt resolves");
  CHECK(resolve_gdi("StretchBlt") != nullptr, "gdi32!StretchBlt resolves");
  CHECK(resolve_gdi("SetStretchBltMode") != nullptr,
        "gdi32!SetStretchBltMode resolves (binkw32 load path)");
  CHECK(resolve_gdi("GetStretchBltMode") != nullptr,
        "gdi32!GetStretchBltMode resolves");
  CHECK(resolve_gdi("CreateCompatibleDC") != nullptr,
        "gdi32!CreateCompatibleDC resolves");
  CHECK(resolve_gdi("CreateCompatibleBitmap") != nullptr,
        "gdi32!CreateCompatibleBitmap resolves");
  CHECK(resolve_gdi("GetStockObject") != nullptr,
        "gdi32!GetStockObject resolves");

  const fn_stock stock = (fn_stock)resolve_gdi("GetStockObject");
  if (stock) {
    void* white = stock(0);   // WHITE_BRUSH
    void* black = stock(4);   // BLACK_BRUSH
    void* nullb = stock(5);   // NULL_BRUSH
    void* oemf  = stock(10);  // OEM_FIXED_FONT
    void* pal   = stock(15);  // DEFAULT_PALETTE
    CHECK(white && black && nullb && oemf && pal,
          "GetStockObject WHITE/BLACK/NULL_BRUSH, OEM_FIXED_FONT, "
          "DEFAULT_PALETTE all non-NULL");
    CHECK(white == stock(0), "GetStockObject stable for the same id");
    const fn_delobj delobj = (fn_delobj)resolve_gdi("DeleteObject");
    CHECK(delobj && delobj(nullb) == 1,
          "DeleteObject on a stock handle is a no-op (TRUE)");
  } else {
    CHECK(false, "GetStockObject callable");
  }

  const fn_getdc getdc = (fn_getdc)resolve_gdi("GetDC");
  const fn_releasedc releasedc = (fn_releasedc)resolve_gdi("ReleaseDC");
  const fn_ccdc ccdc = (fn_ccdc)resolve_gdi("CreateCompatibleDC");
  const fn_ccbmp ccbmp = (fn_ccbmp)resolve_gdi("CreateCompatibleBitmap");
  const fn_blt9 bitblt = (fn_blt9)resolve_gdi("BitBlt");
  const fn_sblt sblt = (fn_sblt)resolve_gdi("StretchBlt");
  const fn_select selobj = (fn_select)resolve_gdi("SelectObject");
  const fn_delete_dc deldc = (fn_delete_dc)resolve_gdi("DeleteDC");
  if (getdc && releasedc && ccdc && ccbmp && bitblt && sblt && selobj && deldc) {
    void* hdc = getdc(nullptr);
    CHECK(hdc != nullptr, "gdi32!GetDC(NULL) handed out a DC record");
    const fn_setstretch setstretch =
        (fn_setstretch)resolve_gdi("SetStretchBltMode");
    const fn_getstretch getstretch =
        (fn_getstretch)resolve_gdi("GetStretchBltMode");
    if (setstretch && getstretch) {
      CHECK(getstretch(hdc) == 3,
            "stretch mode defaults to COLORONCOLOR (3)");
      CHECK(setstretch(hdc, 4) == 3,
            "SetStretchBltMode(HALFTONE) -> previous mode 3");
      CHECK(getstretch(hdc) == 4, "stretch mode round-trips (HALFTONE)");
      CHECK(setstretch(hdc, 9) == 0,
            "invalid stretch mode -> 0 (fail-visible)");
      CHECK(getstretch(hdc) == 4, "invalid set left the mode unchanged");
      CHECK(setstretch(nullptr, 3) == 0,
            "SetStretchBltMode on a garbage DC -> 0 (fail-visible)");
    } else {
      CHECK(false, "stretch-mode surface callable");
    }
    void* memdc = ccdc(hdc);
    CHECK(memdc != nullptr, "CreateCompatibleDC off the window DC");
    void* hbmp = ccbmp(memdc, 64, 64);
    CHECK(hbmp != nullptr, "CreateCompatibleBitmap 64x64 on the memory DC");
    CHECK(selobj(memdc, hbmp) != nullptr, "bitmap selected into the memory DC");
    CHECK(bitblt(memdc, 0, 0, 64, 64, hdc, 0, 0, 0x00CC0020u) == 1,
          "BitBlt SRCCOPY -> TRUE");
    CHECK(sblt(memdc, 0, 0, 32, 32, hdc, 0, 0, 64, 64, 0x00CC0020u) == 1,
          "StretchBlt SRCCOPY -> TRUE");
    CHECK(log_contains("gdi32: BitBlt 64x64") &&
              log_contains("gdi32: StretchBlt"),
          "blits name themselves in the log (fail-visible, never silent)");
    const fn_caps caps = (fn_caps)resolve_gdi("GetDeviceCaps");
    CHECK(caps && caps(hdc, 8) == 1920 && caps(hdc, 10) == 1080 &&
              caps(hdc, 12) == 32 && caps(hdc, 14) == 1,
          "GetDeviceCaps HORZRES/VERTRES/BITSPIXEL/PLANES plausible");

    using fn_otm = u32(TRT_GUEST_ABI*)(void*, u32, void*);
    const fn_otm otm_fn = (fn_otm)resolve_gdi("GetOutlineTextMetricsW");
    CHECK(otm_fn != nullptr, "gdi32!GetOutlineTextMetricsW resolves");
    if (otm_fn) {
      const u32 otm_need = otm_fn(hdc, 0, nullptr);
      CHECK(otm_need > 232,
            "GetOutlineTextMetricsW(0, NULL) queries struct+strings (>232)");
      u8 otm_buf[512] = {};
      CHECK(otm_fn(hdc, sizeof(otm_buf), otm_buf) == otm_need,
            "GetOutlineTextMetricsW fills buffer");
      CHECK(*(u32*)otm_buf == otm_need,
            "GetOutlineTextMetricsW sets otmSize");
      CHECK(*(u64*)(otm_buf + 200) == 232 &&
                ((const u16*)(otm_buf + 232))[0] != 0,
            "OTM otmpFamilyName is an offset to the family string");
      CHECK(otm_fn(hdc, 2, otm_buf) == 0,
            "GetOutlineTextMetricsW refuses buffer smaller than 4 bytes");
    }

    CHECK(releasedc(nullptr, hdc) == 1, "gdi32!ReleaseDC released the window DC");
    CHECK(deldc(memdc) == 1, "DeleteDC released the memory DC");

    // ---- Palettes & DIB color tables (former gaps -> real state) ---------
    {
      using fn_crpal = void*(TRT_GUEST_ABI*)(const void*);
      using fn_selpal = void*(TRT_GUEST_ABI*)(void*, void*, int);
      using fn_realpal = u32(TRT_GUEST_ABI*)(void*);
      using fn_palent = u32(TRT_GUEST_ABI*)(void*, u32, u32, void*);
      using fn_dibct = u32(TRT_GUEST_ABI*)(void*, u32, u32, const void*);
      using fn_getdibct = u32(TRT_GUEST_ABI*)(void*, u32, u32, void*);
      using fn_crdib = void*(TRT_GUEST_ABI*)(void*, const void*, u32, void**, void*, u32);
      auto p_crpal = (fn_crpal)resolve_gdi("CreatePalette");
      auto p_selpal = (fn_selpal)resolve_gdi("SelectPalette");
      auto p_realpal = (fn_realpal)resolve_gdi("RealizePalette");
      auto p_getent = (fn_palent)resolve_gdi("GetPaletteEntries");
      auto p_setdibct = (fn_dibct)resolve_gdi("SetDIBColorTable");
      auto p_getdibct = (fn_getdibct)resolve_gdi("GetDIBColorTable");
      auto p_crdib = (fn_crdib)resolve_gdi("CreateDIBSection");
      CHECK(p_crpal && p_selpal && p_realpal && p_setdibct, "palette + DIB color table exports resolve");
      if (p_crpal && p_selpal && p_realpal && p_getent && p_setdibct && p_getdibct && p_crdib) {
        u8 logpal[4 + 2 * 4] = {};
        *(u16*)(logpal + 0) = 0x0300;
        *(u16*)(logpal + 2) = 2;
        *(u32*)(logpal + 4) = 0x00FF0000u;
        *(u32*)(logpal + 8) = 0x0000FF00u;
        void* hpal = p_crpal(logpal);
        CHECK(hpal != nullptr, "CreatePalette returns real HPALETTE handle");
        u32 entries[2] = {};
        CHECK(p_getent(hpal, 0, 2, entries) == 2 && entries[0] == 0x00FF0000u,
              "GetPaletteEntries reads stored entries");
        void* pdc = ccdc(nullptr);
        void* prev = p_selpal(pdc, hpal, 0);
        CHECK(prev != nullptr && p_realpal(pdc) == 2,
              "SelectPalette + RealizePalette reports 2 realized entries");
        u8 bmi[40] = {};
        *(u32*)(bmi + 0) = 40;
        *(i32*)(bmi + 4) = 8;
        *(i32*)(bmi + 8) = 8;
        *(u16*)(bmi + 12) = 1;
        *(u16*)(bmi + 14) = 8;
        void* dib = p_crdib(pdc, bmi, 0, nullptr, nullptr, 0);
        selobj(pdc, dib);
        u32 ct_in[2] = {0x11223344u, 0x55667788u};
        u32 ct_out[2] = {};
        CHECK(p_setdibct(pdc, 0, 2, ct_in) == 2 && p_getdibct(pdc, 0, 2, ct_out) == 2 &&
                  ct_out[1] == 0x55667788u,
              "SetDIBColorTable/GetDIBColorTable round-trips");
        deldc(pdc);
        const fn_delobj del = (fn_delobj)resolve_gdi("DeleteObject");
        if (del) { del(dib); del(hpal); }
      }
    }

    const fn_delobj delobj2 = (fn_delobj)resolve_gdi("DeleteObject");
    if (delobj2) delobj2(hbmp);  // free the compatible bitmap record
  } else {
    CHECK(false, "boot-path DC/blit surface callable");
  }

  // ---- Desktop text surface: state, metrics, ANSI variants, charset maps ----
  // Every ANSI desktop app (Putty included) drives these; before this suite
  // they were synthesized fail-visible answers or fixed 8x16 constants.
  {
    using fn_getdc = void*(TRT_GUEST_ABI*)(void*);
    using fn_releasedc = i32(TRT_GUEST_ABI*)(void*, void*);
    using fn_crfont = void*(TRT_GUEST_ABI*)(const void*);
    using fn_selobj = void*(TRT_GUEST_ABI*)(void*, void*);
    using fn_ii = i32(TRT_GUEST_ABI*)(void*, i32);
    using fn_i_i = i32(TRT_GUEST_ABI*)(void*);
    using fn_uu = u32(TRT_GUEST_ABI*)(void*, u32);
    using fn_u = u32(TRT_GUEST_ABI*)(void*);
    using fn_getcur = void*(TRT_GUEST_ABI*)(void*, u32);
    using fn_ext = i32(TRT_GUEST_ABI*)(void*, const u16*, i32, void*);
    using fn_exta = i32(TRT_GUEST_ABI*)(void*, const char*, i32, void*);
    using fn_exex = i32(TRT_GUEST_ABI*)(void*, const u16*, i32, i32, i32*, i32*, void*);
    using fn_cw = i32(TRT_GUEST_ABI*)(void*, u32, u32, i32*);
    using fn_tm = i32(TRT_GUEST_ABI*)(void*, void*);
    using fn_tci = i32(TRT_GUEST_ABI*)(void*, void*, u32);
    using fn_etoa = i32(TRT_GUEST_ABI*)(void*, i32, i32, u32, const void*,
                                        const char*, u32, const i32*);
    using fn_getobj = i32(TRT_GUEST_ABI*)(void*, i32, void*);

    auto p_getdc = (fn_getdc)resolve_gdi("GetDC");
    auto p_rel = (fn_releasedc)resolve_gdi("ReleaseDC");
    auto p_crfont = (fn_crfont)resolve_gdi("CreateFontIndirectW");
    auto p_sel = (fn_selobj)resolve_gdi("SelectObject");
    auto p_setbkmode = (fn_ii)resolve_gdi("SetBkMode");
    auto p_getbkmode = (fn_i_i)resolve_gdi("GetBkMode");
    auto p_settc = (fn_uu)resolve_gdi("SetTextColor");
    auto p_setbc = (fn_uu)resolve_gdi("SetBkColor");
    auto p_setta = (fn_uu)resolve_gdi("SetTextAlign");
    auto p_getta = (fn_u)resolve_gdi("GetTextAlign");
    auto p_getcur = (fn_getcur)resolve_gdi("GetCurrentObject");
    auto p_extentw = (fn_ext)resolve_gdi("GetTextExtentPoint32W");
    auto p_extenta = (fn_exta)resolve_gdi("GetTextExtentPoint32A");
    auto p_exexw = (fn_exex)resolve_gdi("GetTextExtentExPointW");
    auto p_charw = (fn_cw)resolve_gdi("GetCharWidth32W");
    auto p_tmw = (fn_tm)resolve_gdi("GetTextMetricsW");
    auto p_tci = (fn_tci)resolve_gdi("TranslateCharsetInfo");
    auto p_etoa = (fn_etoa)resolve_gdi("ExtTextOutA");
    auto p_getobj = (fn_getobj)resolve_gdi("GetObjectA");

    {
      // Name the missing export instead of a bare boolean: a typo'd or
      // unregistered symbol is the whole failure mode this suite guards.
      const struct { const char* n; const void* p; } ex[] = {
          {"GetDC", (const void*)p_getdc},
          {"ReleaseDC", (const void*)p_rel},
          {"CreateFontIndirectW", (const void*)p_crfont},
          {"SelectObject", (const void*)p_sel},
          {"SetBkMode", (const void*)p_setbkmode},
          {"GetBkMode", (const void*)p_getbkmode},
          {"SetTextColor", (const void*)p_settc},
          {"SetBkColor", (const void*)p_setbc},
          {"SetTextAlign", (const void*)p_setta},
          {"GetTextAlign", (const void*)p_getta},
          {"GetCurrentObject", (const void*)p_getcur},
          {"GetTextExtentPoint32W", (const void*)p_extentw},
          {"GetTextExtentPoint32A", (const void*)p_extenta},
          {"GetTextExtentExPointW", (const void*)p_exexw},
          {"GetCharWidth32W", (const void*)p_charw},
          {"GetTextMetricsW", (const void*)p_tmw},
          {"TranslateCharsetInfo", (const void*)p_tci},
          {"ExtTextOutA", (const void*)p_etoa},
          {"GetObjectA", (const void*)p_getobj},
      };
      bool all = true;
      for (const auto& e : ex)
        if (!e.p) { printf("  MISSING export: %s\n", e.n); all = false; }
      CHECK(all,
            "text/state exports resolve (GetBkMode, SetTextAlign, ExtTextOutA, "
            "GetCharWidth32W, GetTextExtentExPointW, TranslateCharsetInfo)");
    }

    if (p_getdc && p_setbkmode && p_getbkmode && p_setta && p_getta &&
        p_getcur && p_extentw && p_exexw && p_charw && p_tci && p_etoa &&
        p_getobj && p_crfont && p_sel && p_settc && p_setbc && p_tmw &&
        p_extenta) {
      void* dc = p_getdc(nullptr);
      CHECK(dc != nullptr, "fresh DC for the text suite");

      CHECK(p_getbkmode(dc) == 2, "fresh DC defaults to OPAQUE background");
      CHECK(p_setbkmode(dc, 1) == 2 && p_getbkmode(dc) == 1,
            "SetBkMode stores TRANSPARENT and returns the old OPAQUE");
      CHECK(p_setbkmode(dc, 7) == 0 && p_getbkmode(dc) == 1,
            "SetBkMode(7) is refused and does not change the stored mode");
      CHECK(p_settc(dc, 0x0000FFu) == 0x000000u,
            "SetTextColor returns the previous black");
      CHECK(p_setbc(dc, 0x123456u) == 0xFFFFFFu,
            "SetBkColor returns the previous white");
      CHECK(p_setta(dc, 6) == 0 && p_getta(dc) == 6,
            "SetTextAlign stores TA_CENTER|TA_TOP and returns the old TA_LEFT");
      CHECK(p_setta(dc, 0x8000u) == 0xFFFFFFFFu && p_getta(dc) == 6,
            "SetTextAlign with an unknown bit -> GDI_ERROR, state unchanged");

      u8 lf[92] = {};
      *(i32*)(lf + 0) = -32;  // lfHeight: 32 px cell
      *(i32*)(lf + 20) = 400; // lfWeight
      const char* face = "Arial";
      for (int i = 0; i < 5; ++i) ((u16*)(lf + 28))[i] = (u16)(u8)face[i];
      void* font = p_crfont(lf);
      CHECK(font != nullptr, "CreateFontIndirectW(-32) for the metrics suite");
      CHECK(p_sel(dc, font) != nullptr, "font selects into the DC");
      CHECK(p_getcur(dc, 6) == font, "GetCurrentObject(OBJ_FONT) -> the font");

      i32 sz[2] = {0, 0};
      const u16 abc[] = {'A', 'B', 'C'};
      CHECK(p_extentw(dc, abc, 3, sz) == 1 && sz[0] == 48 && sz[1] == 32,
            "GetTextExtentPoint32W(3 chars, 32px font) == 48x32 (not 8x16)");
      i32 sza[2] = {0, 0};
      CHECK(p_extenta(dc, "ABC", 3, sza) == 1 && sza[0] == 48 && sza[1] == 32,
            "GetTextExtentPoint32A measures the same cell");

      i32 fit = -1;
      i32 dx[10] = {};
      i32 full[2] = {};
      const u16 ten[] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'};
      CHECK(p_exexw(dc, ten, 10, 50, &fit, dx, full) == 1 && fit == 3 &&
                dx[9] == 160 && full[0] == 160,
            "GetTextExtentExPointW fits 3/10 chars in 50px, extent stays 160");

      i32 widths[3] = {};
      CHECK(p_charw(dc, 'A', 'C', widths) == 1 && widths[0] == 16 &&
                widths[2] == 16,
            "GetCharWidth32W returns one advance per character");

      u8 tm[60] = {};
      CHECK(p_tmw(dc, tm) == 1 && *(i32*)(tm + 0) == 32 &&
                *(i32*)(tm + 20) == 16,
            "GetTextMetricsW follows the selected font (height 32, ave 16)");

      u8 logfonta[60] = {};
      CHECK(p_getobj(font, 60, logfonta) == 60 &&
                logfonta[28] == 'A' && logfonta[31] == 'a',
            "GetObjectA(font) -> LOGFONTA with the face name");

      // Stock font / brush query tests: Qt 6 and Win32 UI toolkits query
      // GetStockObject(DEFAULT_GUI_FONT) and expect GetObjectW/A to fill the
      // font record. Stock objects must answer without a GDI_HANDLE_TAG lookup.
      using fn_getstock = void*(TRT_GUEST_ABI*)(i32);
      auto p_stock = (fn_getstock)resolve_gdi("GetStockObject");
      CHECK(p_stock != nullptr, "gdi32!GetStockObject resolves");
      if (p_stock) {
        void* hgui = p_stock(17);  // DEFAULT_GUI_FONT
        CHECK(hgui != nullptr, "GetStockObject(DEFAULT_GUI_FONT) returns non-null");
        auto p_getobjw = (fn_getobj)resolve_gdi("GetObjectW");
        if (p_getobjw) {
          u8 lfgui[92] = {};
          CHECK(p_getobjw(hgui, 92, lfgui) == 92,
                "GetObjectW on DEFAULT_GUI_FONT fills LOGFONTW");
          CHECK(*(i32*)(lfgui + 0) == -12, "DEFAULT_GUI_FONT lfHeight is -12");
          CHECK(*(i32*)(lfgui + 16) == 400, "DEFAULT_GUI_FONT lfWeight is 400");
          CHECK(lfgui[23] == 1, "DEFAULT_GUI_FONT lfCharSet is DEFAULT_CHARSET");
        }
        u8 lfgui_a[60] = {};
        CHECK(p_getobj(hgui, 60, lfgui_a) == 60,
              "GetObjectA on DEFAULT_GUI_FONT fills LOGFONTA");
        CHECK(strcmp((const char*)(lfgui_a + 28), "Segoe UI") == 0,
              "DEFAULT_GUI_FONT face name is Segoe UI");

        void* hwhite = p_stock(0);  // WHITE_BRUSH
        u8 lb[16] = {};
        auto p_getobjw2 = (fn_getobj)resolve_gdi("GetObjectW");
        CHECK(p_getobjw2 && p_getobjw2(hwhite, 16, lb) == 16 &&
                  *(u32*)(lb + 4) == 0x00FFFFFFu,
              "GetObjectW on WHITE_BRUSH fills LOGBRUSH with 0x00FFFFFF");
      }

      // Non-client metrics: Qt 6 QWindowsFontDatabase requires
      // SystemParametersInfoW(SPI_GETNONCLIENTMETRICS) to discover system fonts.
      using fn_spi_w = int(TRT_STDCALL*)(u32, u32, void*, u32);
      auto p_spiw = (fn_spi_w)resolve_user32("SystemParametersInfoW");
      auto p_spia = (fn_spi_w)resolve_user32("SystemParametersInfoA");
      CHECK(p_spiw != nullptr && p_spia != nullptr,
            "user32!SystemParametersInfoW/A resolve");
      if (p_spiw && p_spia) {
        u8 ncm[504] = {};
        *(u32*)ncm = 504;
        CHECK(p_spiw(0x0029, 504, ncm, 0) == 1,
              "SystemParametersInfoW(SPI_GETNONCLIENTMETRICS) succeeds");
        CHECK(*(i32*)(ncm + 4) == 1, "NONCLIENTMETRICSW iBorderWidth is 1");
        CHECK(*(i32*)(ncm + 408) == -12,
              "NONCLIENTMETRICSW lfMessageFont.lfHeight is -12");

        u8 ncma[344] = {};
        *(u32*)ncma = 344;
        CHECK(p_spia(0x0029, 344, ncma, 0) == 1,
              "SystemParametersInfoA(SPI_GETNONCLIENTMETRICS) succeeds");
        CHECK(strcmp((const char*)(ncma + 4 + 20 + 60 + 8 + 60 + 8 + 60 + 60 + 28),
                     "Segoe UI") == 0,
              "NONCLIENTMETRICSA lfMessageFont.lfFaceName is Segoe UI");

        int smoothing = 0;
        CHECK(p_spiw(0x006E, 0, &smoothing, 0) == 1 && smoothing == 1,
              "SystemParametersInfoW(SPI_GETFONTSMOOTHING) reports enabled");
      }

      u8 cs[32] = {};
      CHECK(p_tci((void*)(uintptr_t)1252, cs, 2) == 1 &&
                *(u32*)(cs + 0) == 0 && *(u32*)(cs + 4) == 1252,
            "TranslateCharsetInfo(CP1252) -> ANSI charset / 1252");
      u8 cs2[32] = {};
      CHECK(p_tci((void*)(uintptr_t)0xDEAD, cs2, 2) == 0,
            "TranslateCharsetInfo(unknown codepage) -> FALSE, no guess");

      CHECK(p_etoa(dc, 0, 0, 0, nullptr, "Hello", 5, nullptr) == 1,
            "ExtTextOutA accepts an ANSI string (no synth path, no crash)");

      if (p_rel) p_rel(nullptr, dc);
    }
  }

  // ---- GDI raster surface: drawing must produce pixels --------------------
  // A desktop app paints through this surface (TextOut -> glyphs, PatBlt ->
  // fill, BitBlt -> copy). Before it existed every one of these answered
  // "not drawn", so "the app booted" proved nothing about what it showed.
  {
    using fn_getdc = void*(TRT_GUEST_ABI*)(void*);
    using fn_releasedc = i32(TRT_GUEST_ABI*)(void*, void*);
    using fn_getpix = u32(TRT_GUEST_ABI*)(void*, i32, i32);
    using fn_setpix = u32(TRT_GUEST_ABI*)(void*, i32, i32, u32);
    using fn_patblt = i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, u32);
    using fn_rect = i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32);
    using fn_moveto = i32(TRT_GUEST_ABI*)(void*, i32, i32, void*);
    using fn_lineto = i32(TRT_GUEST_ABI*)(void*, i32, i32);
    using fn_brush = void*(TRT_GUEST_ABI*)(u32);
    using fn_pen = void*(TRT_GUEST_ABI*)(i32, i32, u32);
    using fn_textouta = i32(TRT_GUEST_ABI*)(void*, i32, i32, const char*, i32);
    using fn_setu = u32(TRT_GUEST_ABI*)(void*, u32);
    using fn_cliprect = i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32);
    using fn_savedc = i32(TRT_GUEST_ABI*)(void*);
    using fn_restoredc = i32(TRT_GUEST_ABI*)(void*, i32);
    using fn_i2 = i32(TRT_GUEST_ABI*)(void*, i32);
    using fn_dib2d = i32(TRT_GUEST_ABI*)(void*, i32, i32, u32, u32, i32, i32,
                                         u32, u32, const void*, const void*, u32);
    using fn_sdib = i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, i32, i32,
                                        i32, i32, const void*, const void*,
                                        u32, u32);
    using fn_bitblt = i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, void*,
                                          i32, i32, u32);
    using fn_stblt = i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, void*,
                                         i32, i32, i32, i32, u32);
    using fn_ext2 = i32(TRT_GUEST_ABI*)(void*, const char*, i32, void*);

    auto g_getdc = (fn_getdc)resolve_gdi("GetDC");
    auto g_rel = (fn_releasedc)resolve_gdi("ReleaseDC");
    auto g_getpix = (fn_getpix)resolve_gdi("GetPixel");
    auto g_setpix = (fn_setpix)resolve_gdi("SetPixel");
    auto g_patblt = (fn_patblt)resolve_gdi("PatBlt");
    auto g_rect = (fn_rect)resolve_gdi("Rectangle");
    auto g_moveto = (fn_moveto)resolve_gdi("MoveToEx");
    auto g_lineto = (fn_lineto)resolve_gdi("LineTo");
    auto g_brush = (fn_brush)resolve_gdi("CreateSolidBrush");
    auto g_pen = (fn_pen)resolve_gdi("CreatePen");
    auto g_textouta = (fn_textouta)resolve_gdi("TextOutA");
    auto g_settc = (fn_setu)resolve_gdi("SetTextColor");
    auto g_setbc = (fn_setu)resolve_gdi("SetBkColor");
    auto g_setbkmode = (fn_i2)resolve_gdi("SetBkMode");
    auto g_clip = (fn_cliprect)resolve_gdi("IntersectClipRect");
    auto g_savedc = (fn_savedc)resolve_gdi("SaveDC");
    auto g_restoredc = (fn_restoredc)resolve_gdi("RestoreDC");
    auto g_ccdc = (void*(TRT_GUEST_ABI*)(void*))resolve_gdi("CreateCompatibleDC");
    auto g_bitblt = (fn_bitblt)resolve_gdi("BitBlt");
    auto g_sblt = (fn_stblt)resolve_gdi("StretchBlt");
    auto g_sel = (void*(TRT_GUEST_ABI*)(void*, void*))resolve_gdi("SelectObject");
    auto g_dib2d = (fn_dib2d)resolve_gdi("SetDIBitsToDevice");
    auto g_sdib = (fn_sdib)resolve_gdi("StretchDIBits");
    auto g_exta = (fn_ext2)resolve_gdi("GetTextExtentPoint32A");
    auto g_crfont = (void*(TRT_GUEST_ABI*)(const void*))resolve_gdi(
        "CreateFontIndirectW");

    const bool have = g_getdc && g_rel && g_getpix && g_setpix && g_patblt &&
                      g_rect && g_moveto && g_lineto && g_brush && g_pen &&
                      g_textouta && g_settc && g_setbc && g_setbkmode &&
                      g_clip && g_savedc && g_restoredc && g_ccdc &&
                      g_bitblt && g_sblt && g_sel && g_dib2d && g_sdib &&
                      g_exta && g_crfont;
    CHECK(have, "raster surface exports resolve (draw, blit, DIB, clip, "
                "SaveDC/RestoreDC)");
    if (have) {
      void* dc = g_getdc(nullptr);
      // Background: opaque white over the whole surface.
      CHECK(g_patblt(dc, 0, 0, 1920, 1080, 0x00F00021u) == 1,
            "PatBlt(PATCOPY) fills with the white stock brush");
      CHECK(g_getpix(dc, 0, 0) == 0x00FFFFFFu,
            "GetPixel reads back the filled white");

      CHECK(g_setpix(dc, 10, 10, 0x0000FFu) == 0x0000FFu &&
                g_getpix(dc, 10, 10) == 0x0000FFu,
            "SetPixel/GetPixel round-trip COLORREF 0x0000FF");
      CHECK(g_getpix(dc, 5000, 5000) == 0xFFFFFFFFu,
            "GetPixel outside the surface -> CLR_INVALID");

      // Text: opaque background + glyph coverage in the text colour.
      g_setbc(dc, 0x00FFFFFFu);
      g_settc(dc, 0x00FF0000u);  // blue in COLORREF (0x00BBGGRR)
      g_setbkmode(dc, 2);
      CHECK(g_textouta(dc, 40, 40, "Wg", 2) == 1,
            "TextOutA draws into the DC surface");
      i64 ink_blue = 0, ink_bg = 0;
      for (i32 y = 40; y < 56; ++y) {
        for (i32 x = 40; x < 56; ++x) {
          const u32 c = g_getpix(dc, x, y);
          if (c == 0x00FF0000u) ++ink_blue;
          if (c != 0x00FFFFFFu) ++ink_bg;
        }
      }
      CHECK(ink_blue > 0 && ink_bg > ink_blue,
            "glyph pixels use the DC text colour and blend coverage "
            "(not a solid block)");

      // A brush selection must not change text metrics (real per-type state).
      u8 lf[92] = {};
      *(i32*)(lf + 0) = -32;
      void* font32 = g_crfont(lf);
      g_sel(dc, font32);
      i32 szm[2] = {};
      g_exta(dc, "ABC", 3, szm);
      void* brush = g_brush(0x0000FF00u);
      g_sel(dc, brush);
      i32 szm2[2] = {};
      g_exta(dc, "ABC", 3, szm2);
      CHECK(szm[0] == 48 && szm2[0] == 48 && szm2[1] == 32,
            "selecting a brush leaves the font's metrics alone");

      // Clip rectangle really confines drawing.
      bool cl = false;
      cl = g_clip(dc, 600, 600, 620, 620) == 2;
      g_patblt(dc, 590, 590, 60, 60, 0x00000042u);  // BLACKNESS
      CHECK(cl && g_getpix(dc, 610, 610) == 0x00000000u &&
                g_getpix(dc, 590, 590) == 0x00FFFFFFu &&
                g_getpix(dc, 640, 640) == 0x00FFFFFFu,
            "IntersectClipRect confines PatBlt to the clip rectangle");
      // IntersectClipRect can only shrink the clip; a NULL region restores
      // the full surface (that is how a repaint after scroll starts over).
      auto g_selrgn = (i32(TRT_GUEST_ABI*)(void*, void*))resolve_gdi(
          "SelectClipRgn");
      CHECK(g_selrgn && g_selrgn(dc, nullptr) == 2,
            "SelectClipRgn(NULL) restores the full-surface clip");

      // Rectangle fills with the selected brush and frames with the pen.
      g_sel(dc, brush);  // 0x0000FF00 green
      CHECK(g_rect(dc, 700, 700, 740, 740) == 1,
            "Rectangle draws with the selected brush");
      CHECK(g_getpix(dc, 720, 720) == 0x0000FF00u,
            "Rectangle interior is the brush colour (COLORREF green)");

      // FillRect (user32, brush passed as an argument) must paint too: dialogs
      // and controls repaint themselves with it.
      auto g_fillrect = (i32(TRT_GUEST_ABI*)(void*, const void*, void*))
          resolve_user32("FillRect");
      i32 fr[4] = {760, 700, 820, 740};
      auto g_brush2 = (fn_brush)resolve_gdi("CreateSolidBrush");
      void* fbrush = g_brush2 ? g_brush2(0x00FF0000u) : nullptr;  // blue
      CHECK(g_fillrect && fbrush && g_fillrect(dc, fr, fbrush) == 1 &&
                g_getpix(dc, 800, 720) == 0x00FF0000u,
            "FillRect paints the rectangle in the given brush");

      // DrawText layout: single line, and DT_CALCRECT sizing.
      auto g_drawtext = (i32(TRT_GUEST_ABI*)(void*, const char*, i32, void*,
                                            u32))resolve_user32("DrawTextA");
      i32 dr[4] = {40, 120, 400, 180};
      const i32 th = g_drawtext ? g_drawtext(dc, "Desktop", 7, dr, 0x20u) : -1;
      i32 ink = 0;
      for (i32 y = 120; y < 180; ++y)
        for (i32 x = 40; x < 400; ++x)
          if (g_getpix(dc, x, y) != 0x00FFFFFFu) ++ink;
      CHECK(th == 32 && ink > 0,
            "DrawTextA draws a single line and reports the 32px cell height");
      i32 cr[4] = {0, 0, 0, 0};
      const i32 ch = g_drawtext ? g_drawtext(dc, "AB", 2, cr, 0x420u) : -1;
      CHECK(ch == 32 && cr[2] == 32 && cr[3] == 32,
            "DrawTextA(DT_CALCRECT) measures 2 chars of the selected 32px "
            "font");

      // LineTo/MoveToEx paints a one-pixel pen line.
      void* pen = g_pen(0, 1, 0x000000FFu);  // red
      g_sel(dc, pen);
      CHECK(g_moveto(dc, 800, 800, nullptr) == 1 &&
                g_lineto(dc, 830, 800) == 1,
            "MoveToEx/LineTo accept the line");
      CHECK(g_getpix(dc, 815, 800) == 0x000000FFu,
            "LineTo pixels carry the pen colour (COLORREF red)");

      // BitBlt copies real pixels between DCs.
      void* mem = g_ccdc(dc);
      g_patblt(mem, 0, 0, 16, 16, 0x00000042u);  // blacken the source
      CHECK(g_bitblt(dc, 900, 900, 16, 16, mem, 0, 0, 0x00CC0020u) == 1,
            "BitBlt SRCCOPY returns TRUE");
      CHECK(g_getpix(dc, 905, 905) == 0x00000000u &&
                g_getpix(dc, 930, 930) == 0x00FFFFFFu,
            "BitBlt copied the source block and nothing outside it");
      CHECK(g_sblt(dc, 940, 940, 32, 32, mem, 0, 0, 16, 16, 0x00CC0020u) == 1 &&
                g_getpix(dc, 955, 955) == 0x00000000u,
            "StretchBlt scales the source block into the destination");

      // StretchDIBits decodes and scales a 2x2 24bpp DIB to 16x16.
      u8 bmi[40] = {};
      *(u32*)(bmi + 0) = 40;
      *(i32*)(bmi + 4) = 2;
      *(i32*)(bmi + 8) = 2;
      *(u16*)(bmi + 12) = 1;
      *(u16*)(bmi + 14) = 24;
      // 24bpp rows are padded to 4 bytes: 2 px = 6 bytes + 2 pad = 8/row.
      u8 bits[16] = {
          0x00, 0x00, 0xFF, 0x00, 0x00, 0xFF, 0x00, 0x00,  // BGR row
          0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00,  // BGR row
      };
      CHECK(g_dib2d(dc, 1000, 1000, 2, 2, 0, 0, 0, 2, bits, bmi, 0) == 2,
            "SetDIBitsToDevice decodes a 24bpp BI_RGB DIB");
      CHECK(g_sdib(dc, 1020, 1000, 16, 16, 0, 0, 2, 2, bits, bmi, 0,
                   0x00CC0020u) == 2,
            "StretchDIBits scales the DIB to 16x16");
      CHECK(g_getpix(dc, 1025, 1005) != 0x00FFFFFFu,
            "StretchDIBits wrote pixels into the DC surface");

      // SaveDC/RestoreDC restore text state for real.
      g_setbkmode(dc, 2);
      const i32 lvl = g_savedc(dc);
      g_setbkmode(dc, 1);
      CHECK(lvl > 0 && g_restoredc(dc, -1) == 1,
            "SaveDC returns a level and RestoreDC(-1) pops it");
      // and an unmatched restore is a named FALSE, never a silent success
      CHECK(g_restoredc(dc, -1) == 0,
            "RestoreDC with nothing saved -> FALSE");

      // ---- RoundRect / Arc / Pie / Chord are real geometry ----------
      g_setbkmode(dc, 1);
      g_sel(dc, nullptr);
      void* green_brush = g_brush ? g_brush(0x0000FF00u) : nullptr;
      void* red_pen = g_pen ? g_pen(0, 1, 0x000000FFu) : nullptr;
      if (green_brush) g_sel(dc, green_brush);
      if (red_pen) g_sel(dc, red_pen);
      auto g_roundrect = (i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, i32,
                                              i32))resolve_gdi("RoundRect");
      CHECK(g_roundrect && g_roundrect(dc, 1500, 100, 1700, 260, 40, 40) == 1,
            "RoundRect accepts the call");
      CHECK(g_getpix(dc, 1502, 102) == 0x00FFFFFFu &&
                g_getpix(dc, 1600, 180) == 0x0000FF00u,
            "RoundRect leaves the corner empty and fills the middle (rounded)");

      auto g_arc = (i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, i32, i32,
                                        i32, i32))resolve_gdi("Arc");
      CHECK(g_arc && g_arc(dc, 1500, 300, 1700, 500, 1500, 400, 1700, 400) == 1,
            "Arc accepts the radial points");
      // Half ellipse from left-middle to right-middle: y-down screen, so the
      // counter-clockwise half is the top one.
      bool arc_pixel = false;
      for (i32 y = 300; y <= 340 && !arc_pixel; ++y)
        for (i32 x = 1560; x <= 1640 && !arc_pixel; ++x)
          if (g_getpix(dc, x, y) == 0x000000FFu) arc_pixel = true;
      CHECK(arc_pixel, "Arc painted the top half of its bounding ellipse");

      auto g_pie = (i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, i32, i32,
                                        i32, i32))resolve_gdi("Pie");
      if (green_brush) g_sel(dc, green_brush);
      CHECK(g_pie && g_pie(dc, 1720, 300, 1860, 440, 1720, 370, 1860, 370) == 1,
            "Pie accepts the radial points");
      CHECK(g_getpix(dc, 1790, 340) == 0x0000FF00u,
            "Pie filled the wedge between its radii");
      auto g_chord = (i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, i32, i32,
                                          i32, i32))resolve_gdi("Chord");
      CHECK(g_chord && g_chord(dc, 1720, 500, 1860, 640, 1720, 570, 1860, 570) ==
                            1,
            "Chord accepts the radial points");

      // ---- GDI paths: record, fill, stroke, clip --------------------
      auto g_beginpath = (i32(TRT_GUEST_ABI*)(void*))resolve_gdi("BeginPath");
      auto g_endpath = (i32(TRT_GUEST_ABI*)(void*))resolve_gdi("EndPath");
      auto g_fillpath = (i32(TRT_GUEST_ABI*)(void*))resolve_gdi("FillPath");
      auto g_strokepath = (i32(TRT_GUEST_ABI*)(void*))resolve_gdi("StrokePath");
      auto g_selclippath = (i32(TRT_GUEST_ABI*)(void*, i32))
          resolve_gdi("SelectClipPath");
      auto g_getpath = (i32(TRT_GUEST_ABI*)(void*, void*, void*, i32))
          resolve_gdi("GetPath");
      auto g_setfillmode = (i32(TRT_GUEST_ABI*)(void*, i32))
          resolve_gdi("SetPolyFillMode");
      auto g_pathtorgn = (i32(TRT_GUEST_ABI*)(void*))resolve_gdi("PathToRegion");

      // Recording intercepts the paint calls: nothing lands until replay.
      CHECK(g_beginpath && g_beginpath(dc) == 1 &&
                g_rect(dc, 1100, 100, 1200, 200) == 1 && g_endpath &&
                g_endpath(dc) == 1,
            "BeginPath/Rectangle/EndPath record the path");
      CHECK(g_getpix(dc, 1150, 150) == 0x00FFFFFFu,
            "the recorded rectangle painted nothing before replay");
      CHECK(g_fillpath && g_fillpath(dc) == 1 &&
                g_getpix(dc, 1150, 150) == 0x0000FF00u,
            "FillPath filled the recorded rectangle with the brush");

      // StrokePath strokes an open polyline with the pen.
      g_beginpath(dc);
      g_moveto(dc, 1250, 100, nullptr);
      g_lineto(dc, 1250, 200);
      g_endpath(dc);
      CHECK(g_strokepath && g_strokepath(dc) == 1 &&
                g_getpix(dc, 1250, 150) == 0x000000FFu,
            "StrokePath stroked the recorded polyline with the pen");

      // GetPath reports the vertices and their PT_* types.
      i32 pts[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
      u8 types[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      const i32 nv = g_getpath ? g_getpath(dc, pts, types, 8) : -1;
      CHECK(nv == 2 && pts[0] == 1250 && pts[1] == 100 && types[0] == 6 &&
                types[1] == 2,
            "GetPath returns the vertices with PT_MOVETO/PT_LINETO types");

      // Nested rectangles wound the same way: ALTERNATE leaves a hole,
      // WINDING fills straight over it.
      auto nested = [&]() {
        g_beginpath(dc);
        g_rect(dc, 1300, 100, 1400, 200);
        g_rect(dc, 1320, 120, 1380, 180);
        g_endpath(dc);
      };
      nested();
      g_setfillmode(dc, 1);
      g_fillpath(dc);
      const bool hole = g_getpix(dc, 1350, 150) == 0x00FFFFFFu;
      nested();
      g_setfillmode(dc, 2);
      g_fillpath(dc);
      const bool wound = g_getpix(dc, 1350, 150) == 0x0000FF00u;
      g_setfillmode(dc, 1);
      CHECK(hole && wound,
            "ALTERNATE leaves the nested hole, WINDING fills through it");

      // SelectClipPath(RGN_AND) clips later drawing to the path pixels.
      g_beginpath(dc);
      g_rect(dc, 1100, 300, 1200, 400);
      g_endpath(dc);
      CHECK(g_selclippath && g_selclippath(dc, 1) == 1,
            "SelectClipPath(RGN_AND) accepts the recorded rectangle");
      g_patblt(dc, 1000, 250, 300, 200, 0x00000042u);
      CHECK(g_getpix(dc, 1150, 350) == 0x00000000u &&
                g_getpix(dc, 1250, 350) == 0x00FFFFFFu,
            "the path clip kept the inside and rejected the outside");
      g_selrgn(dc, nullptr);  // SelectClipRgn restores the full clip again
      g_patblt(dc, 1000, 250, 300, 200, 0x00FF0062u);
      CHECK(g_getpix(dc, 1250, 350) == 0x00FFFFFFu,
            "SelectClipRgn(NULL) dropped the path clip mask");

      g_beginpath(dc);
      g_rect(dc, 1100, 500, 1200, 600);
      g_endpath(dc);
      CHECK(g_pathtorgn && g_pathtorgn(dc) != 0,
            "PathToRegion returns a region handle for the recorded path");

      // ---- GDI Region Hit-Testing and Operations ----
      auto g_crrgn = (void*(TRT_GUEST_ABI*)(i32, i32, i32, i32))resolve_gdi("CreateRectRgn");
      auto g_ptinrgn = (int(TRT_GUEST_ABI*)(void*, int, int))resolve_gdi("PtInRegion");
      auto g_rectinrgn = (int(TRT_GUEST_ABI*)(void*, const void*))resolve_gdi("RectInRegion");
      auto g_combinergn = (int(TRT_GUEST_ABI*)(void*, void*, void*, int))resolve_gdi("CombineRgn");
      auto g_delobj_rgn = (int(TRT_GUEST_ABI*)(void*))resolve_gdi("DeleteObject");

      if (g_crrgn && g_ptinrgn && g_rectinrgn && g_combinergn) {
        void* r1 = g_crrgn(100, 100, 200, 200);
        void* r2 = g_crrgn(150, 150, 250, 250);
        void* rdst = g_crrgn(0, 0, 0, 0);

        CHECK(g_ptinrgn(r1, 150, 150) == 1, "PtInRegion(150, 150) inside [100,200)");
        CHECK(g_ptinrgn(r1, 100, 100) == 1, "PtInRegion(100, 100) on top-left edge inside [100,200)");
        CHECK(g_ptinrgn(r1, 200, 200) == 0, "PtInRegion(200, 200) on bottom-right boundary outside");
        CHECK(g_ptinrgn(r1, 50, 50) == 0, "PtInRegion(50, 50) outside [100,200)");

        i32 rect_inside[4] = {120, 120, 180, 180};
        i32 rect_overlap[4] = {150, 150, 250, 250};
        i32 rect_outside[4] = {0, 0, 50, 50};
        CHECK(g_rectinrgn(r1, rect_inside) == 1, "RectInRegion fully contained inside");
        CHECK(g_rectinrgn(r1, rect_overlap) == 1, "RectInRegion overlapping edge inside");
        CHECK(g_rectinrgn(r1, rect_outside) == 0, "RectInRegion outside returns 0");

        // CombineRgn: RGN_AND = 1
        int c_res = g_combinergn(rdst, r1, r2, 1);
        CHECK(c_res == 2, "CombineRgn(AND) returns SIMPLEREGION");
        CHECK(g_ptinrgn(rdst, 175, 175) == 1, "AND region contains intersection (175,175)");
        CHECK(g_ptinrgn(rdst, 120, 120) == 0, "AND region excludes non-intersection (120,120)");

        if (g_delobj_rgn) {
          g_delobj_rgn(r1);
          g_delobj_rgn(r2);
          g_delobj_rgn(rdst);
        }
      }

      // ---- GDI+ renders on the same DC surface ----------------------
      auto gp_start = (i32(TRT_GUEST_ABI*)(u64*, const void*, void*))
          resolve_gdiplus("GdiplusStartup");
      auto gp_fromhdc = (i32(TRT_GUEST_ABI*)(void*, void**))
          resolve_gdiplus("GdipCreateFromHDC");
      auto gp_fill = (i32(TRT_GUEST_ABI*)(u32, void**))resolve_gdiplus(
          "GdipCreateSolidFill");
      auto gp_fillrect = (i32(TRT_GUEST_ABI*)(void*, void*, i32, i32, i32, i32))
          resolve_gdiplus("GdipFillRectangleI");
      u64 gp_token = 0;
      void* gp = nullptr;
      void* gp_brush = nullptr;
      CHECK(gp_start && gp_start(&gp_token, nullptr, nullptr) == 0,
            "GdiplusStartup -> Ok");
      CHECK(gp_fromhdc && gp_fromhdc(dc, &gp) == 0 && gp,
            "GdipCreateFromHDC binds a Graphics to the DC");
      // 50% blue over white must blend, not overwrite: modern UI fades do this.
      CHECK(gp_fill && gp_fill(0x800000FFu, &gp_brush) == 0 && gp_brush,
            "GdipCreateSolidFill keeps an ARGB brush");
      CHECK(gp_fillrect && gp_fillrect(gp, gp_brush, 1500, 700, 100, 60) == 0,
            "GdipFillRectangleI accepts the rectangle");
      CHECK(g_getpix(dc, 1550, 730) == 0x00FF7F7Fu,
            "GDI+ ARGB fill blended 50% blue over white (0x7F7FFF)");

      auto gp_pen1 = (i32(TRT_GUEST_ABI*)(u32, float, i32, void**))
          resolve_gdiplus("GdipCreatePen1");
      auto gp_line = (i32(TRT_GUEST_ABI*)(void*, void*, i32, i32, i32, i32))
          resolve_gdiplus("GdipDrawLineI");
      void* gp_pen = nullptr;
      CHECK(gp_pen1 && gp_pen1(0xFFFF0000u, 3.0f, 2, &gp_pen) == 0 && gp_pen,
            "GdipCreatePen1 keeps an ARGB pen with a width");
      CHECK(gp_line && gp_line(gp, gp_pen, 1500, 800, 1600, 800) == 0,
            "GdipDrawLineI draws");
      CHECK(g_getpix(dc, 1550, 801) == 0x000000FFu,
            "GDI+ pen width 3 covers more than the centre row (COLORREF red)");

      auto gp_fontfam = (i32(TRT_GUEST_ABI*)(const u16*, void*, void**))
          resolve_gdiplus("GdipCreateFontFamilyFromName");
      auto gp_font = (i32(TRT_GUEST_ABI*)(void*, float, i32, i32, void**))
          resolve_gdiplus("GdipCreateFont");
      auto gp_string = (i32(TRT_GUEST_ABI*)(void*, const u16*, i32, void*,
                                            const void*, void*, void*))
          resolve_gdiplus("GdipDrawString");
      auto gp_measure = (i32(TRT_GUEST_ABI*)(void*, const u16*, i32, void*,
                                             const void*, void*, void*, void*,
                                             void*))resolve_gdiplus(
          "GdipMeasureString");
      static const u16 k_gp_text[] = {'G', 'd', 'i', '+', 0};
      void* gp_family = nullptr;
      void* gp_typeface = nullptr;
      CHECK(gp_fontfam && gp_font, "GDI+ font entry points resolve");
      if (gp_fontfam) gp_fontfam(k_gp_text, nullptr, &gp_family);
      if (gp_font) gp_font(gp_family, 24.0f, 0, 2, &gp_typeface);
      float layout[4] = {1500.0f, 900.0f, 300.0f, 40.0f};
      void* text_brush = nullptr;
      if (gp_fill) gp_fill(0xFF000000u, &text_brush);
      CHECK(gp_string && gp_string(gp, k_gp_text, 4, gp_typeface, layout,
                                   nullptr, text_brush) == 0,
            "GdipDrawString draws with the requested em size");
      i32 text_ink = 0;
      for (i32 y = 900; y < 940; ++y)
        for (i32 x = 1500; x < 1560; ++x)
          if (g_getpix(dc, x, y) == 0x00000000u) ++text_ink;
      CHECK(text_ink > 10, "GdipDrawString left glyph pixels on the surface");
      float bounds[4] = {0, 0, 0, 0};
      CHECK(gp_measure && gp_measure(gp, k_gp_text, 4, gp_typeface, layout,
                                     nullptr, bounds, nullptr, nullptr) == 0 &&
                bounds[2] > 0 && bounds[3] >= 24,
            "GdipMeasureString reports the laid-out extent");

      // Bitmap -> DrawImage: the pixels the caller owns must reach the DC.
      auto gp_bmp = (i32(TRT_GUEST_ABI*)(i32, i32, i32, i32, void*, void**))
          resolve_gdiplus("GdipCreateBitmapFromScan0");
      auto gp_drawimg = (i32(TRT_GUEST_ABI*)(void*, void*, i32, i32))
          resolve_gdiplus("GdipDrawImageI");
      u32 image_px[4] = {0xFFFF8000u, 0xFFFF8000u, 0xFFFF8000u, 0xFFFF8000u};
      void* gp_image = nullptr;
      CHECK(gp_bmp && gp_bmp(2, 2, 8, 0x26200Au, image_px, &gp_image) == 0 &&
                gp_image,
            "GdipCreateBitmapFromScan0 wraps caller pixels");
      CHECK(gp_drawimg && gp_drawimg(gp, gp_image, 1700, 900) == 0,
            "GdipDrawImageI draws the bitmap");
      CHECK(g_getpix(dc, 1700, 900) == 0x000080FFu,
            "GDI+ bitmap pixels carry their ARGB colours (orange)");

      // Path display list -> FillPath paints it.
      auto gp_path = (i32(TRT_GUEST_ABI*)(i32, void**))resolve_gdiplus(
          "GdipCreatePath");
      auto gp_pathrect = (i32(TRT_GUEST_ABI*)(void*, float, float, float, float))
          resolve_gdiplus("GdipAddPathRectangle");
      auto gp_fillpath = (i32(TRT_GUEST_ABI*)(void*, void*, void*))
          resolve_gdiplus("GdipFillPath");
      void* gp_shape = nullptr;
      void* path_brush = nullptr;
      if (gp_fill) gp_fill(0xFF00FF00u, &path_brush);
      CHECK(gp_path && gp_path(0, &gp_shape) == 0 && gp_shape &&
                gp_pathrect(gp_shape, 1500.0f, 960.0f, 40.0f, 20.0f) == 0 &&
                gp_fillpath(gp, path_brush, gp_shape) == 0,
            "GdipFillPath replays the recorded path");
      CHECK(g_getpix(dc, 1520, 970) == 0x0000FF00u,
            "GDI+ path fill landed on the DC surface");

      // ---- GDI+ affine transform ------------------------------------
      // Scale 2x about the origin: a 20x20 rect at (10,10) paints 40x40 at
      // (20,20). Before this, GdipScaleTransform returned NotImplemented.
      auto gp_scale = (i32(TRT_GUEST_ABI*)(void*, float, float, i32))
          resolve_gdiplus("GdipScaleTransform");
      auto gp_reset = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus(
          "GdipResetTransform");
      auto gp_rotate = (i32(TRT_GUEST_ABI*)(void*, float, i32))
          resolve_gdiplus("GdipRotateTransform");
      auto gp_translate = (i32(TRT_GUEST_ABI*)(void*, float, float, i32))
          resolve_gdiplus("GdipTranslateTransform");
      CHECK(gp_scale && gp_scale(gp, 2.0f, 2.0f, 0) == 0,
            "GdipScaleTransform returns Ok");
      CHECK(gp_fill && gp_fill(0xFF0000FFu, &path_brush) == 0 &&
                gp_fillrect(gp, path_brush, 10, 10, 20, 20) == 0,
            "GdipFillRectangleI draws under the scaled transform");
      CHECK(g_getpix(dc, 24, 24) == 0x00FF0000u &&
                g_getpix(dc, 58, 58) == 0x00FF0000u &&
                g_getpix(dc, 62, 62) == 0x00FFFFFFu,
            "the scaled fill covered 40x40 device pixels, not 20x20");
      // Translate is applied after the scale (prepend order): +100,+0 in
      // device space moves the scaled rect right by exactly 100 px.
      CHECK(gp_translate && gp_translate(gp, 100.0f, 0.0f, 0) == 0 &&
                gp_fillrect(gp, path_brush, 10, 10, 20, 20) == 0 &&
                g_getpix(dc, 124, 24) == 0x00FF0000u,
            "GdipTranslateTransform composes with the scale transform");
      // Rotation about the rect's centre (420,410) by 90 degrees turns the
      // 40x20 rect into a 20x40 one spanning x 410..430, y 390..430.
      CHECK(gp_reset && gp_reset(gp) == 0 &&
                gp_translate(gp, -420.0f, -410.0f, 0) == 0 &&
                gp_rotate && gp_rotate(gp, 90.0f, 0) == 0 &&
                gp_translate(gp, 420.0f, 410.0f, 0) == 0 &&
                gp_fillrect(gp, path_brush, 400, 400, 40, 20) == 0,
            "GdipRotateTransform returns Ok and the rotated fill runs");
      CHECK(g_getpix(dc, 420, 400) == 0x00FF0000u &&
                g_getpix(dc, 405, 410) != 0x00FF0000u &&
                g_getpix(dc, 440, 400) != 0x00FF0000u,
            "the rotated rectangle covers its rotated footprint only");
      if (gp_reset) gp_reset(gp);

      // Matrix objects: create, invert, and transform a point round-trip.
      auto gp_mkmat = (i32(TRT_GUEST_ABI*)(float, float, float, float, float,
                                           float, void**))
          resolve_gdiplus("GdipCreateMatrix2");
      auto gp_invmat = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus(
          "GdipInvertMatrix");
      auto gp_xfpts = (i32(TRT_GUEST_ABI*)(void*, void*, i32))resolve_gdiplus(
          "GdipTransformMatrixPoints");
      auto gp_delmat = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus(
          "GdipDeleteMatrix");
      void* mat = nullptr;
      CHECK(gp_mkmat && gp_mkmat(2.0f, 0.0f, 0.0f, 2.0f, 10.0f, 20.0f, &mat) ==
                            0 && mat,
            "GdipCreateMatrix2 makes a matrix object");
      float pt[2] = {3.0f, 4.0f};
      CHECK(gp_xfpts && gp_xfpts(mat, pt, 1) == 0 && pt[0] == 16.0f &&
                pt[1] == 28.0f,
            "GdipTransformMatrixPoints applies scale then translation");
      CHECK(gp_invmat && gp_invmat(mat) == 0 && gp_xfpts(mat, pt, 1) == 0 &&
                pt[0] == 3.0f && pt[1] == 4.0f,
            "GdipInvertMatrix round-trips the transformed point");
      if (gp_delmat) gp_delmat(mat);

      // ---- msimg32 composites --------------------------------------
      auto mi_alpha = (i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, void*,
                                           i32, i32, i32, i32, u32))
          resolve_msimg32("AlphaBlend");
      auto mi_grad = (i32(TRT_GUEST_ABI*)(void*, void*, u32, void*, u32, u32))
          resolve_msimg32("GradientFill");
      auto mi_tblt = (i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, void*, i32,
                                          i32, i32, i32, u32))
          resolve_msimg32("TransparentBlt");
      g_patblt(dc, 1200, 990, 40, 40, 0x00000042u);   // source: black block
      g_patblt(dc, 1260, 990, 40, 40, 0x00FF0062u);   // destination: white
      CHECK(mi_alpha && mi_alpha(dc, 1260, 990, 40, 40, dc, 1200, 990, 40, 40,
                                 0x00800000u) == 1,
            "AlphaBlend AC_SRC_OVER accepts the blend");
      CHECK(g_getpix(dc, 1280, 1010) == 0x007F7F7Fu,
            "AlphaBlend 50% black over white is mid grey");
      CHECK(mi_alpha && mi_alpha(dc, 1260, 1040, 40, 40, dc, 1200, 990, 40, 40,
                                 0x00FF0000u) == 1 &&
                g_getpix(dc, 1280, 1060) == 0x00000000u,
            "AlphaBlend at SourceConstantAlpha 255 copies the source");
      g_patblt(dc, 1320, 990, 40, 40, 0x00FF0062u);   // white again
      CHECK(mi_tblt && mi_tblt(dc, 1320, 990, 40, 40, dc, 1200, 990, 40, 40,
                               0x00FFFFFFu) == 1 &&
                g_getpix(dc, 1340, 1010) == 0x00000000u,
            "TransparentBlt copies pixels that are not the colour key");
      g_patblt(dc, 1320, 1040, 40, 40, 0x00FF0062u);  // white again
      CHECK(mi_tblt && mi_tblt(dc, 1320, 1040, 40, 40, dc, 1200, 990, 40, 40,
                               0x00000000u) == 1 &&
                g_getpix(dc, 1340, 1060) == 0x00FFFFFFu,
            "TransparentBlt skips every pixel equal to the colour key");
      struct { u32 x, y; u16 r, g, b, a; } verts[2];
      verts[0].x = 1400; verts[0].y = 990;
      verts[0].r = 0xFF00; verts[0].g = 0; verts[0].b = 0; verts[0].a = 0;
      verts[1].x = 1900; verts[1].y = 1030;
      verts[1].r = 0; verts[1].g = 0; verts[1].b = 0xFFFF; verts[1].a = 0;
      u32 mesh[2] = {0, 1};
      CHECK(mi_grad && mi_grad(dc, verts, 2, mesh, 1, 0) == 1,
            "GradientFill GRADIENT_FILL_RECT_H accepts the mesh");
      const u32 left = g_getpix(dc, 1401, 1010);
      const u32 right = g_getpix(dc, 1899, 1010);
      char gradmsg[160];
      snprintf(gradmsg, sizeof(gradmsg),
               "GradientFill ramps red on the left (0x%06x) to blue on the "
               "right (0x%06x)",
               left, right);
      CHECK((left & 0xFF) > 150 && ((left >> 16) & 0xFF) < 100 &&
                ((right >> 16) & 0xFF) > 150 && (right & 0xFF) < 100,
            gradmsg);
      CHECK(mi_grad && mi_grad(dc, verts, 2, mesh, 1, 2) == 0,
            "GradientFill GRADIENT_FILL_TRIANGLE -> FALSE (named gap)");

      // ---- Latin-1 text coverage + real scrolling -------------------
      CHECK(trt_font8x16::kGlyphIndex[0xE9] != trt_font8x16::kGlyphMissing,
            "Latin-1 glyph coverage is compiled in (U+00E9 e-acute)");
      i32 acute_ink = 0;
      {
        const int slot = trt_font8x16::kGlyphIndex[0xE9];
        for (i32 y = 0; y < trt_font8x16::kGlyphH; ++y)
          for (i32 x = 0; x < trt_font8x16::kGlyphW; ++x)
            if (trt_font8x16::kGlyphCoverage[slot][y][x]) ++acute_ink;
      }
      CHECK(acute_ink > 20,
            "the e-acute glyph is a real raster, not a placeholder box");
      // ScrollWindowEx moves pixels: a 20px red band at y=700..719 must move
      // up to y=680..699 when the window scrolls by dy=+20 (GDI semantics).
      g_patblt(dc, 300, 660, 200, 100, 0x00FF0062u);  // white the area
      void* band_brush = g_brush ? g_brush(0x000000FFu) : nullptr;  // red
      if (band_brush) {
        i32 band[4] = {300, 700, 500, 720};
        auto g_fillrect2 = (i32(TRT_GUEST_ABI*)(void*, const void*, void*))
            resolve_user32("FillRect");
        if (g_fillrect2) g_fillrect2(dc, band, band_brush);
      }
      CHECK(g_getpix(dc, 400, 710) == 0x000000FFu,
            "the scroll test band is painted red");
      trt_raster::scroll(dc, 0, 20, 300, 660, 500, 740);
      char scrollmsg[200];
      snprintf(scrollmsg, sizeof(scrollmsg),
               "raster scroll moved the band up by the scrolled amount "
               "(680..699=0x%06x 700..719=0x%06x 720+=0x%06x)",
               g_getpix(dc, 400, 690), g_getpix(dc, 400, 710),
               g_getpix(dc, 400, 730));
      CHECK(g_getpix(dc, 400, 690) == 0x000000FFu &&
                g_getpix(dc, 400, 710) == 0x00FFFFFFu,
            scrollmsg);

      // ---- Boolean clip: ExcludeClipRect hole + ExtSelectClipRgn ----
      {
        auto p_exclude = (i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32))
            resolve_gdi("ExcludeClipRect");
        auto p_extsel = (i32(TRT_GUEST_ABI*)(void*, void*, i32))
            resolve_gdi("ExtSelectClipRgn");
        auto p_selclip = (i32(TRT_GUEST_ABI*)(void*, void*))
            resolve_gdi("SelectClipRgn");
        auto p_rectrgn = (void*(TRT_GUEST_ABI*)(i32, i32, i32, i32))
            resolve_gdi("CreateRectRgn");
        auto p_ptvis = (i32(TRT_GUEST_ABI*)(void*, i32, i32))
            resolve_gdi("PtVisible");
        auto p_rectvis = (i32(TRT_GUEST_ABI*)(void*, const void*))
            resolve_gdi("RectVisible");
        auto p_save = (i32(TRT_GUEST_ABI*)(void*))resolve_gdi("SaveDC");
        auto p_restore = (i32(TRT_GUEST_ABI*)(void*, i32))
            resolve_gdi("RestoreDC");
        CHECK(p_exclude && p_extsel && p_selclip && p_rectrgn && p_ptvis &&
                  p_rectvis && p_save && p_restore,
              "clip exports resolve");
        // Start from a known full clip, white the test area.
        p_selclip(dc, nullptr);
        g_patblt(dc, 60, 900, 200, 120, 0x00FF0062u);  // WHITENESS
        const i32 lvl = p_save(dc);
        CHECK(lvl > 0, "SaveDC before clip test");
        // Exclude the centre: painting black over the whole area must
        // leave the hole white and blacken the surround.
        const i32 ex_type = p_exclude(dc, 110, 940, 210, 980);
        CHECK(ex_type == 3, "ExcludeClipRect centre -> COMPLEXREGION");
        CHECK(p_ptvis(dc, 160, 960) == 0, "PtVisible inside hole is FALSE");
        CHECK(p_ptvis(dc, 80, 920) == 1, "PtVisible outside hole is TRUE");
        i32 hole_rect[4] = {120, 950, 200, 970};
        CHECK(p_rectvis(dc, hole_rect) == 0,
              "RectVisible fully inside hole is FALSE");
        g_patblt(dc, 60, 900, 200, 120, 0x00000042u);  // BLACKNESS
        CHECK(g_getpix(dc, 160, 960) == 0x00FFFFFFu,
              "ExcludeClipRect hole is not painted");
        CHECK(g_getpix(dc, 80, 920) == 0x00000000u,
              "ExcludeClipRect surround is painted");
        // RestoreDC must bring back the pre-exclude (full) clip incl. mask.
        CHECK(p_restore(dc, lvl) == 1, "RestoreDC after clip test");
        CHECK(p_ptvis(dc, 160, 960) == 1,
              "RestoreDC removes the clip hole");
        g_patblt(dc, 60, 900, 200, 120, 0x00FF0062u);
        // ExtSelectClipRgn RGN_AND intersects (was: replaced).
        void* rgn_a = p_rectrgn(60, 900, 160, 1020);
        void* rgn_b = p_rectrgn(110, 900, 260, 1020);
        CHECK(p_extsel(dc, rgn_a, 5) == 2, "ExtSelectClipRgn COPY simple");
        CHECK(p_extsel(dc, rgn_b, 1) == 2, "ExtSelectClipRgn AND simple");
        CHECK(p_ptvis(dc, 130, 960) == 1 && p_ptvis(dc, 80, 960) == 0 &&
                  p_ptvis(dc, 200, 960) == 0,
              "ExtSelectClipRgn AND keeps only the overlap");
        // RGN_DIFF subtracts.
        CHECK(p_extsel(dc, rgn_b, 4) == 1,
              "ExtSelectClipRgn DIFF of overlap -> NULLREGION");
        // RGN_OR unions disjoint rects -> complex, both sides visible.
        p_selclip(dc, nullptr);
        void* rgn_c = p_rectrgn(60, 900, 100, 940);
        void* rgn_d = p_rectrgn(200, 980, 260, 1020);
        p_extsel(dc, rgn_c, 5);
        CHECK(p_extsel(dc, rgn_d, 2) == 3, "ExtSelectClipRgn OR complex");
        g_patblt(dc, 60, 900, 200, 120, 0x00000042u);
        CHECK(g_getpix(dc, 80, 920) == 0x00000000u &&
                  g_getpix(dc, 230, 1000) == 0x00000000u &&
                  g_getpix(dc, 150, 960) == 0x00FFFFFFu,
              "ExtSelectClipRgn OR paints both rects, not the gap");
        p_selclip(dc, nullptr);
        g_patblt(dc, 60, 900, 200, 120, 0x00FF0062u);

        // GDI+ clip is applied to the raster + ResetClip restores.
        auto gp_setclip = (i32(TRT_GUEST_ABI*)(void*, i32, i32, i32, i32, i32))
            resolve_gdiplus("GdipSetClipRectI");
        auto gp_resetclip = (i32(TRT_GUEST_ABI*)(void*))
            resolve_gdiplus("GdipResetClip");
        auto gp_fromhdc2 = (i32(TRT_GUEST_ABI*)(void*, void**))
            resolve_gdiplus("GdipCreateFromHDC");
        auto gp_fill2 = (i32(TRT_GUEST_ABI*)(u32, void**))
            resolve_gdiplus("GdipCreateSolidFill");
        auto gp_fillrect2 =
            (i32(TRT_GUEST_ABI*)(void*, void*, i32, i32, i32, i32))
                resolve_gdiplus("GdipFillRectangleI");
        void* gp2 = nullptr;
        void* gp2_brush = nullptr;
        CHECK(gp_setclip && gp_resetclip && gp_fromhdc2 && gp_fill2 &&
                  gp_fillrect2,
              "GDI+ clip exports resolve");
        CHECK(gp_fromhdc2(dc, &gp2) == 0 && gp2, "GDI+ clip Graphics");
        CHECK(gp_fill2(0xFFFF0000u, &gp2_brush) == 0 && gp2_brush,
              "GDI+ clip brush");
        CHECK(gp_setclip(gp2, 60, 900, 100, 120, 0) == 0,
              "GdipSetClipRectI Replace");
        CHECK(gp_fillrect2(gp2, gp2_brush, 60, 900, 200, 120) == 0,
              "GDI+ fill under clip");
        CHECK(g_getpix(dc, 80, 960) == 0x000000FFu &&
                  g_getpix(dc, 200, 960) == 0x00FFFFFFu,
              "GDI+ clip discards paint outside the clip rect");
        CHECK(gp_resetclip(gp2) == 0, "GdipResetClip");
        CHECK(gp_fillrect2(gp2, gp2_brush, 160, 900, 100, 120) == 0,
              "GDI+ fill after ResetClip");
        CHECK(g_getpix(dc, 200, 960) == 0x000000FFu,
              "GdipResetClip restores painting");
        g_patblt(dc, 60, 900, 200, 120, 0x00FF0062u);
      }

      // GDI+ dash pen + gradient line brush (real raster paths).
      {
        auto gp_pen2 = (i32(TRT_GUEST_ABI*)(u32, float, i32, void**))
            resolve_gdiplus("GdipCreatePen1");
        auto gp_dash = (i32(TRT_GUEST_ABI*)(void*, i32))resolve_gdiplus(
            "GdipSetPenDashStyle");
        auto gp_line2 =
            (i32(TRT_GUEST_ABI*)(void*, void*, i32, i32, i32, i32))
                resolve_gdiplus("GdipDrawLineI");
        auto gp_grad = (i32(TRT_GUEST_ABI*)(const void*, u32, u32, float,
                                            i32, i32, void**))
            resolve_gdiplus("GdipCreateLineBrushFromRectWithAngleI");
        auto gp_fillrect2 =
            (i32(TRT_GUEST_ABI*)(void*, void*, i32, i32, i32, i32))
                resolve_gdiplus("GdipFillRectangleI");
        void* gfx2 = nullptr;
        auto gp_fromhdc3 = (i32(TRT_GUEST_ABI*)(void*, void**))
            resolve_gdiplus("GdipCreateFromHDC");
        CHECK(gp_fromhdc3(dc, &gfx2) == 0 && gfx2, "GDI+ dash Graphics");
        void* pen2 = nullptr;
        CHECK(gp_pen2(0xFF000000u, 1.0f, 2, &pen2) == 0 && pen2,
              "GDI+ dash pen");
        CHECK(gp_dash(pen2, 1) == 0, "GdipSetPenDashStyle Dash");
        gp_line2(gfx2, pen2, 0, 1040, 40, 1040);
        CHECK(g_getpix(dc, 1, 1040) == 0x00000000u,
              "dash pen paints dash segment");
        CHECK(g_getpix(dc, 3, 1040) == 0x00FFFFFFu, "dash pen leaves gaps");
        CHECK(g_getpix(dc, 4, 1040) == 0 && g_getpix(dc, 7, 1040) == 0x00ffffffu,
              "dash resumes after the gap and repeats");
        gp_line2(gfx2, pen2, 30, 1041, 15, 1041);
        CHECK(g_getpix(dc, 27, 1041) == 0x00ffffffu && g_getpix(dc, 26, 1041) == 0,
              "reverse dash keeps phase from the first endpoint");
        CHECK(gp_dash(pen2, 2) == 0, "dot style accepted");
        gp_line2(gfx2, pen2, 50, 1040, 50, 1049);
        CHECK(g_getpix(dc, 50, 1040) == 0 && g_getpix(dc, 50, 1041) == 0x00ffffffu &&
              g_getpix(dc, 50, 1042) == 0, "vertical dot spacing");
        void* wide = nullptr;
        CHECK(gp_pen2(0xff000000u, 2.0f, 2, &wide) == 0 && gp_dash(wide, 1) == 0,
              "two-pixel dashed pen");
        gp_line2(gfx2, wide, -2, 1044, 20, 1044);
        CHECK(g_getpix(dc, 3, 1044) == 0 && g_getpix(dc, 4, 1044) == 0x00ffffffu &&
              g_getpix(dc, 5, 1044) == 0x00ffffffu && g_getpix(dc, 6, 1044) == 0,
              "clipping keeps phase and a two-pixel gap");
        auto release_pen = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus("GdipDeletePen");
        CHECK(release_pen && release_pen(wide) == 0, "release wide dashed pen");
        i32 grect[4] = {0, 1050, 100, 20};
        void* gbrush = nullptr;
        CHECK(gp_grad(grect, 0xFF000000u, 0xFFFFFFFFu, 0.0f, 0, 0,
                      &gbrush) == 0 && gbrush,
              "gradient line brush created");
        gp_fillrect2(gfx2, gbrush, 0, 1050, 100, 20);
        CHECK(g_getpix(dc, 2, 1060) < 0x00202020u,
              "gradient brush dark at start");
        CHECK(g_getpix(dc, 97, 1060) > 0x00E0E0E0u,
              "gradient brush light at end");
        const u32 mid = g_getpix(dc, 50, 1060);
        CHECK(mid > 0x00606060u && mid < 0x00A0A0A0u,
              "gradient brush mid blends");
      }

      // BMP dump is the offline evidence path.
      CHECK(trt_raster::dump_bmp(dc, "/tmp/tir_gdi_raster_test.bmp"),
            "raster surface dumps a BMP");
      FILE* bf = fopen("/tmp/tir_gdi_raster_test.bmp", "rb");
      long bsz = 0;
      if (bf) { fseek(bf, 0, SEEK_END); bsz = ftell(bf); fclose(bf); }
      CHECK(bsz == 54 + (long)1920 * 1080 * 3,
            "BMP dump has the full 24bpp body");
      CHECK(trt_raster::non_background_pixels(dc, 0x00FFFFFFu) > 1000,
            "the surface holds real painted pixels");

      // Releasing the DC drops the surface: no stale pixels for a reused DC.
      g_rel(nullptr, dc);
      CHECK(g_getpix(dc, 10, 10) == 0xFFFFFFFFu,
            "ReleaseDC drops the surface (GetPixel -> CLR_INVALID)");
    }
  }

  // ---- Swarm hardening (Dec 18): GDI+ NULL arrays, Scan0 stride, bitmap height ----
  {
    using gp_lines_i = i32(TRT_GUEST_ABI*)(void*, void*, const void*, i32);
    using gp_fill_rects = i32(TRT_GUEST_ABI*)(void*, void*, const void*, i32);
    using gp_poly = i32(TRT_GUEST_ABI*)(void*, void*, const void*, i32);
    using gp_fill_poly = i32(TRT_GUEST_ABI*)(void*, void*, const void*, i32, i32);
    using gp_path_lines = i32(TRT_GUEST_ABI*)(void*, const void*, i32);
    using gp_scan0 = i32(TRT_GUEST_ABI*)(i32, i32, i32, i32, void*, void**);
    auto lines_i = (gp_lines_i)resolve_gdiplus("GdipDrawLinesI");
    auto lines_f = (gp_lines_i)resolve_gdiplus("GdipDrawLines");
    auto fill_rects = (gp_fill_rects)resolve_gdiplus("GdipFillRectanglesI");
    auto draw_poly = (gp_poly)resolve_gdiplus("GdipDrawPolygonI");
    auto fill_poly = (gp_fill_poly)resolve_gdiplus("GdipFillPolygonI");
    auto path_lines = (gp_path_lines)resolve_gdiplus("GdipAddPathLines");
    auto path_poly = (gp_path_lines)resolve_gdiplus("GdipAddPathPolygon");
    auto path_poly_i = (gp_path_lines)resolve_gdiplus("GdipAddPathPolygonI");
    auto scan0 = (gp_scan0)resolve_gdiplus("GdipCreateBitmapFromScan0");
    CHECK(lines_i && lines_f && fill_rects && draw_poly && fill_poly && path_lines &&
              path_poly && path_poly_i && scan0,
          "hardening: GDI+ array entry points resolve");
    if (lines_i && lines_f && fill_rects && draw_poly && fill_poly && path_lines &&
        path_poly && path_poly_i && scan0) {
      CHECK(lines_i(nullptr, nullptr, nullptr, 4) == 2,
            "GdipDrawLinesI(NULL points, 4) -> InvalidParameter, no crash");
      CHECK(lines_f(nullptr, nullptr, nullptr, 4) == 2,
            "GdipDrawLines(NULL points, 4) -> InvalidParameter, no crash");
      CHECK(lines_i(nullptr, nullptr, nullptr, 1) == 0,
            "GdipDrawLinesI with fewer than 2 points draws nothing");
      CHECK(fill_rects(nullptr, nullptr, nullptr, 2) == 2,
            "GdipFillRectanglesI(NULL rects, 2) -> InvalidParameter, no crash");
      CHECK(draw_poly(nullptr, nullptr, nullptr, 3) == 2,
            "GdipDrawPolygonI(NULL points) -> InvalidParameter, no crash");
      CHECK(fill_poly(nullptr, nullptr, nullptr, 3, 0) == 2,
            "GdipFillPolygonI(NULL points) -> InvalidParameter, no crash");
      CHECK(path_lines(nullptr, nullptr, 3) == 2,
            "GdipAddPathLines(NULL points, 3) -> InvalidParameter, no crash");
      CHECK(path_poly(nullptr, nullptr, 3) == 2,
            "GdipAddPathPolygon(NULL points) -> InvalidParameter, no crash");
      CHECK(path_poly_i(nullptr, nullptr, 3) == 2,
            "GdipAddPathPolygonI(NULL points) -> InvalidParameter, no crash");
      void* bmp = nullptr;
      CHECK(scan0(4, 2, 4, 0x26200Au, nullptr, &bmp) == 2 && bmp == nullptr,
            "GdipCreateBitmapFromScan0 rejects a stride narrower than a row");
      bmp = nullptr;
      CHECK(scan0(4, 2, 16, 0x26200Au, nullptr, &bmp) == 0 && bmp,
            "GdipCreateBitmapFromScan0 accepts a full-width stride");
      auto dispose = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus("GdipDisposeImage");
      if (dispose && bmp) dispose(bmp);
    }
  }

  // ---- Wine MSIX export completion (Lane 5: gdi32 + gdiplus) ----
  {
    // 1. Verify every new gdi32.dll export resolves
    static const char* k_new_gdi32[] = {
        "GetGraphicsMode", "ModifyWorldTransform", "CombineTransform",
        "GetDCOrgEx", "GetCurrentPositionEx", "GetDCBrushColor", "GetDCPenColor",
        "SetPixelV", "GetNearestColor", "CreateICA", "CreateICW",
        "SetBrushOrgEx", "GetBrushOrgEx", "SetArcDirection", "GetArcDirection",
        "SetMiterLimit", "GetMiterLimit", "GdiGetBatchLimit", "GdiSetBatchLimit",
        "SetBoundsRect", "GetBoundsRect", "CreateRoundRectRgn", "CreatePolyPolygonRgn",
        "EqualRgn", "OffsetClipRgn", "GetRegionData", "ExtCreateRegion",
        "GetRandomRgn", "FillRgn", "FrameRgn", "PaintRgn", "InvertRgn",
        "GdiTransparentBlt", "GdiGradientFill", "CreateBitmapIndirect",
        "GetBitmapBits", "SetBitmapBits", "SetBitmapDimensionEx", "GetBitmapDimensionEx",
        "AddFontMemResourceEx", "RemoveFontMemResourceEx",
        "AddFontResourceExA", "RemoveFontResourceExA",
        "EnumFontFamiliesA", "EnumFontFamiliesW", "EnumFontFamiliesExA",
        "EnumFontsA", "EnumFontsW", "GetFontUnicodeRanges", "GetGlyphIndicesA",
        "GetTextFaceW", "GetTextFaceA", "GetCharABCWidthsW", "GetCharABCWidthsA",
        "GetCharWidthFloatW", "GetCharWidthFloatA", "GetKerningPairsA",
        "GetTextCharset", "GetTextCharsetInfo",
        "ResizePalette", "AnimatePalette", "GetSystemPaletteUse", "SetSystemPaletteUse",
        "GetICMProfileA", "SetICMMode", "PolyPolygon", "PolyPolyline",
    };
    int gdi32_resolved = 0;
    for (const char* name : k_new_gdi32) {
      if (trt_resolve_module(nullptr, "gdi32.dll", name, 0)) ++gdi32_resolved;
    }
    CHECK(gdi32_resolved == (int)(sizeof(k_new_gdi32) / sizeof(k_new_gdi32[0])),
          "all 67 new gdi32.dll exports resolve");

    // 2. Verify every new gdiplus.dll export resolves
    static const char* k_new_gdiplus[] = {
        "GdipGraphicsClear", "GdipFlush",
        "GdipGetCompositingMode", "GdipGetCompositingQuality",
        "GdipGetInterpolationMode", "GdipGetPixelOffsetMode",
        "GdipGetTextRenderingHint", "GdipGetPageUnit",
        "GdipSetPageScale", "GdipGetPageScale",
        "GdipScaleWorldTransform", "GdipResetWorldTransform", "GdipMultiplyWorldTransform",
        "GdipSetClipRect", "GdipSetClipRegion",
        "GdipGetClipBounds", "GdipGetClipBoundsI",
        "GdipGetVisibleClipBounds", "GdipGetVisibleClipBoundsI", "GdipIsClipEmpty",
        "GdipCreateRegion", "GdipCreateRegionRect", "GdipCreateRegionRectI",
        "GdipDeleteRegion", "GdipCloneRegion",
        "GdipCombineRegionRect", "GdipCombineRegionRectI", "GdipCombineRegionRegion",
        "GdipIsVisibleRegionPoint", "GdipIsVisibleRegionPointI",
        "GdipGetRegionBounds", "GdipGetRegionBoundsI",
        "GdipSetEmpty", "GdipSetInfinite", "GdipTranslateRegion", "GdipTranslateRegionI",
        "GdipDrawArc", "GdipDrawPie", "GdipDrawPolygon",
        "GdipDrawRectangles", "GdipDrawRectanglesI",
        "GdipFillPolygon", "GdipFillPolygon2", "GdipFillPolygon2I",
        "GdipFillRectangles", "GdipFillRegion",
        "GdipGetPenColor", "GdipGetPenWidth", "GdipGetPenDashStyle",
        "GdipClonePen", "GdipSetPenMode", "GdipGetPenMode",
        "GdipCreateHatchBrush", "GdipGetHatchStyle",
        "GdipGetHatchForegroundColor", "GdipGetHatchBackgroundColor",
        "GdipCreateLineBrush", "GdipCreateLineBrushI",
        "GdipCreateLineBrushFromRect", "GdipCreateLineBrushFromRectI",
        "GdipAddPathRectangleI", "GdipAddPathEllipseI", "GdipAddPathLineI",
        "GdipAddPathArcI", "GdipAddPathPath", "GdipClonePath",
        "GdipGetPointCount", "GdipGetPathFillMode", "GdipSetPathFillMode",
        "GdipGetPathWorldBounds", "GdipGetPathWorldBoundsI",
        "GdipIsMatrixIdentity", "GdipIsMatrixInvertible", "GdipIsMatrixEqual",
        "GdipVectorTransformMatrixPoints", "GdipShearMatrix",
        "GdipCreateFontFromLogfontW", "GdipCloneFont", "GdipGetFontUnit",
        "GdipGetFontHeightGivenDPI", "GdipGetEmHeight",
        "GdipGetGenericFontFamilySerif", "GdipGetGenericFontFamilyMonospace",
        "GdipStringFormatGetGenericDefault", "GdipCloneStringFormat",
        "GdipGetStringFormatAlign", "GdipGetStringFormatLineAlign",
        "GdipSetStringFormatFlags", "GdipGetStringFormatFlags",
        "GdipSetStringFormatTrimming", "GdipGetStringFormatTrimming",
        "GdipNewPrivateFontCollection", "GdipDeletePrivateFontCollection",
        "GdipPrivateAddFontFile", "GdipPrivateAddMemoryFont",
        "GdipLoadImageFromFile", "GdipCreateBitmapFromGraphics",
        "GdipCloneBitmapArea", "GdipCloneBitmapAreaI",
        "GdipGetImageDimension", "GdipGetImageType", "GdipGetImageFlags",
        "GdipGetImageHorizontalResolution", "GdipGetImageVerticalResolution",
        "GdipGetImageBounds", "GdipGetImageDecodersSize", "GdipGetImageDecoders",
        "GdipImageGetFrameDimensionsCount", "GdipImageGetFrameDimensionsList",
        "GdipImageGetFrameCount", "GdipImageSelectActiveFrame",
        "GdipCloneImageAttributes",
    };
    int gp_resolved = 0;
    for (const char* name : k_new_gdiplus) {
      if (resolve_gdiplus(name)) ++gp_resolved;
    }
    CHECK(gp_resolved == (int)(sizeof(k_new_gdiplus) / sizeof(k_new_gdiplus[0])),
          "all 113 new gdiplus.dll exports resolve");

    // 3. Functional tests for new gdi32.dll APIs
    auto fn_CreateCompatDC = (void*(TRT_GUEST_ABI*)(void*))trt_resolve_module(nullptr, "gdi32.dll", "CreateCompatibleDC", 0);
    auto fn_DeleteDC = (int(TRT_GUEST_ABI*)(void*))trt_resolve_module(nullptr, "gdi32.dll", "DeleteDC", 0);
    auto fn_DeleteObject = (int(TRT_GUEST_ABI*)(void*))trt_resolve_module(nullptr, "gdi32.dll", "DeleteObject", 0);
    auto fn_SetGraphicsMode = (int(TRT_GUEST_ABI*)(void*, int))trt_resolve_module(nullptr, "gdi32.dll", "SetGraphicsMode", 0);
    auto fn_GetGraphicsMode = (int(TRT_GUEST_ABI*)(void*))trt_resolve_module(nullptr, "gdi32.dll", "GetGraphicsMode", 0);
    auto fn_SetWorldTransform = (int(TRT_GUEST_ABI*)(void*, const float*))trt_resolve_module(nullptr, "gdi32.dll", "SetWorldTransform", 0);
    auto fn_GetWorldTransform = (int(TRT_GUEST_ABI*)(void*, float*))trt_resolve_module(nullptr, "gdi32.dll", "GetWorldTransform", 0);
    auto fn_ModifyWorldTransform = (int(TRT_GUEST_ABI*)(void*, const float*, u32))trt_resolve_module(nullptr, "gdi32.dll", "ModifyWorldTransform", 0);
    auto fn_CombineTransform = (int(TRT_GUEST_ABI*)(float*, const float*, const float*))trt_resolve_module(nullptr, "gdi32.dll", "CombineTransform", 0);
    auto fn_CreateRectRgn = (void*(TRT_GUEST_ABI*)(i32, i32, i32, i32))trt_resolve_module(nullptr, "gdi32.dll", "CreateRectRgn", 0);
    auto fn_EqualRgn = (int(TRT_GUEST_ABI*)(void*, void*))trt_resolve_module(nullptr, "gdi32.dll", "EqualRgn", 0);
    auto fn_GetRegionData = (u32(TRT_GUEST_ABI*)(void*, u32, void*))trt_resolve_module(nullptr, "gdi32.dll", "GetRegionData", 0);
    auto fn_ExtCreateRegion = (void*(TRT_GUEST_ABI*)(const float*, u32, const void*))trt_resolve_module(nullptr, "gdi32.dll", "ExtCreateRegion", 0);
    auto fn_GetRgnBox = (int(TRT_GUEST_ABI*)(void*, void*))trt_resolve_module(nullptr, "gdi32.dll", "GetRgnBox", 0);
    auto fn_AddFontMem = (void*(TRT_GUEST_ABI*)(void*, u32, void*, u32*))trt_resolve_module(nullptr, "gdi32.dll", "AddFontMemResourceEx", 0);
    auto fn_RemFontMem = (int(TRT_GUEST_ABI*)(void*))trt_resolve_module(nullptr, "gdi32.dll", "RemoveFontMemResourceEx", 0);
    auto fn_GetUnicodeRanges = (u32(TRT_GUEST_ABI*)(void*, void*))trt_resolve_module(nullptr, "gdi32.dll", "GetFontUnicodeRanges", 0);
    auto fn_GetTextFaceA = (int(TRT_GUEST_ABI*)(void*, int, char*))trt_resolve_module(nullptr, "gdi32.dll", "GetTextFaceA", 0);
    auto fn_GetCharABCW = (int(TRT_GUEST_ABI*)(void*, u32, u32, void*))trt_resolve_module(nullptr, "gdi32.dll", "GetCharABCWidthsW", 0);
    auto fn_SetBoundsRect = (u32(TRT_GUEST_ABI*)(void*, const void*, u32))trt_resolve_module(nullptr, "gdi32.dll", "SetBoundsRect", 0);
    auto fn_GetBoundsRect = (u32(TRT_GUEST_ABI*)(void*, void*, u32))trt_resolve_module(nullptr, "gdi32.dll", "GetBoundsRect", 0);
    auto fn_CreateDIB = (void*(TRT_GUEST_ABI*)(void*, const void*, u32, void**, void*, u32))trt_resolve_module(nullptr, "gdi32.dll", "CreateDIBSection", 0);
    auto fn_SetBmBits = (i32(TRT_GUEST_ABI*)(void*, u32, const void*))trt_resolve_module(nullptr, "gdi32.dll", "SetBitmapBits", 0);
    auto fn_GetBmBits = (i32(TRT_GUEST_ABI*)(void*, i32, void*))trt_resolve_module(nullptr, "gdi32.dll", "GetBitmapBits", 0);
    auto fn_SetBmDim = (int(TRT_GUEST_ABI*)(void*, int, int, void*))trt_resolve_module(nullptr, "gdi32.dll", "SetBitmapDimensionEx", 0);
    auto fn_GetBmDim = (int(TRT_GUEST_ABI*)(void*, void*))trt_resolve_module(nullptr, "gdi32.dll", "GetBitmapDimensionEx", 0);

    void* dc = fn_CreateCompatDC(nullptr);
    CHECK(dc != nullptr, "Lane5 gdi32: CreateCompatibleDC succeeds");
    if (dc) {
      CHECK(fn_GetGraphicsMode(dc) == 1, "default graphics mode is GM_COMPATIBLE");
      CHECK(fn_SetGraphicsMode(dc, 2) == 1 && fn_GetGraphicsMode(dc) == 2, "SetGraphicsMode -> GM_ADVANCED");
      float xf1[6] = {2.0f, 0.0f, 0.0f, 2.0f, 10.0f, 20.0f};
      float xf2[6] = {1.0f, 0.0f, 0.0f, 1.0f, 5.0f, 7.0f};
      float xfo[6] = {};
      CHECK(fn_CombineTransform(xfo, xf1, xf2) == 1 && xfo[0] == 2.0f && xfo[4] == 15.0f && xfo[5] == 27.0f,
            "CombineTransform multiplies 2x3 affine matrices");
      CHECK(fn_SetWorldTransform(dc, xf1) == 1, "SetWorldTransform succeeds in GM_ADVANCED");
      CHECK(fn_ModifyWorldTransform(dc, xf2, 3) == 1, "ModifyWorldTransform RIGHTMULTIPLY");
      float cur[6] = {};
      CHECK(fn_GetWorldTransform(dc, cur) == 1 && cur[4] == 15.0f && cur[5] == 27.0f,
            "GetWorldTransform reflects ModifyWorldTransform");
      CHECK(fn_ModifyWorldTransform(dc, nullptr, 1) == 1 && fn_GetWorldTransform(dc, cur) == 1 &&
            cur[0] == 1.0f && cur[4] == 0.0f,
            "ModifyWorldTransform MWT_IDENTITY resets to identity");

      // Regions: EqualRgn, GetRegionData, ExtCreateRegion
      void* r1 = fn_CreateRectRgn(10, 20, 50, 60);
      void* r2 = fn_CreateRectRgn(10, 20, 50, 60);
      CHECK(r1 && r2 && fn_EqualRgn(r1, r2) == 1, "EqualRgn returns TRUE for matching rects");
      u32 rsz = fn_GetRegionData(r1, 0, nullptr);
      CHECK(rsz == 48u, "GetRegionData queries 48 bytes for 1-rect region");
      u8 rbuf[64] = {};
      CHECK(fn_GetRegionData(r1, sizeof(rbuf), rbuf) == 48u, "GetRegionData fills RGNDATA");
      float shift[6] = {1.0f, 0.0f, 0.0f, 1.0f, 5.0f, 10.0f};
      void* r3 = fn_ExtCreateRegion(shift, rsz, rbuf);
      i32 box[4] = {};
      CHECK(r3 && fn_GetRgnBox(r3, box) == 2 && box[0] == 15 && box[1] == 30 && box[2] == 55 && box[3] == 70,
            "ExtCreateRegion round-trips RGNDATA with XFORM");
      fn_DeleteObject(r1); fn_DeleteObject(r2); fn_DeleteObject(r3);

      // Fonts: AddFontMemResourceEx, GetFontUnicodeRanges, GetTextFaceA, GetCharABCWidthsW
      // Minimal real sfnt: header + 'name' table (family "TestFace").
      u8 fake_ttf[128] = {};
      auto be16 = [&](int off, u16 v) {
        fake_ttf[off] = (u8)(v >> 8); fake_ttf[off + 1] = (u8)v;
      };
      auto be32 = [&](int off, u32 v) {
        fake_ttf[off] = (u8)(v >> 24); fake_ttf[off + 1] = (u8)(v >> 16);
        fake_ttf[off + 2] = (u8)(v >> 8); fake_ttf[off + 3] = (u8)v;
      };
      be32(0, 0x00010000); be16(4, 1);           // sfnt, 1 table
      memcpy(fake_ttf + 12, "name", 4);
      be32(20, 28); be32(24, 6 + 12 + 16);       // name at 28, len 34
      be16(28, 0); be16(30, 1); be16(32, 18);    // fmt, count, storage
      be16(34, 3); be16(36, 1); be16(38, 0x409); // platform/enc/lang
      be16(40, 1); be16(42, 16); be16(44, 0);    // nameID1, len, off
      const char* fam = "TestFace";
      for (int i = 0; i < 8; ++i) be16(46 + i * 2, (u16)fam[i]);
      u32 nfonts = 99;
      void* fh = fn_AddFontMem(fake_ttf, sizeof(fake_ttf), nullptr, &nfonts);
      CHECK(fh != nullptr && nfonts == 1u && fn_RemFontMem(fh) == 1 && fn_RemFontMem(fh) == 0,
            "AddFontMemResourceEx / RemoveFontMemResourceEx lifecycle");
      u8 garbage[16] = {1, 2, 3, 4};
      nfonts = 99;
      CHECK(fn_AddFontMem(garbage, sizeof(garbage), nullptr, &nfonts) == nullptr &&
                nfonts == 0,
            "AddFontMemResourceEx rejects non-sfnt garbage");
      u8 gs[24] = {};
      *(u32*)gs = 24;
      CHECK(fn_GetUnicodeRanges(dc, nullptr) == 24u && fn_GetUnicodeRanges(dc, gs) == 24u &&
            *(u32*)(gs + 8) == 191u && *(u32*)(gs + 12) == 2u &&
            *(u16*)(gs + 20) == 0xA0u,
            "GetFontUnicodeRanges reports Latin-1 coverage (191, 2 ranges)");
      char face[32] = {};
      CHECK(fn_GetTextFaceA(dc, sizeof(face), face) > 1 && face[0] != 0,
            "GetTextFaceA returns selected font face name");
      i32 abc[6] = {};
      CHECK(fn_GetCharABCW(dc, 'A', 'B', abc) == 1 && abc[1] > 0 && abc[4] > 0,
            "GetCharABCWidthsW fills ABC widths");

      // BoundsRect
      i32 brc[4] = {5, 10, 40, 50}, out_brc[4] = {};
      fn_SetBoundsRect(dc, brc, 0x0001u | 0x0004u | 0x0002u);
      fn_GetBoundsRect(dc, out_brc, 0);
      CHECK(out_brc[0] == 5 && out_brc[1] == 10 && out_brc[2] == 40 && out_brc[3] == 50,
            "SetBoundsRect / GetBoundsRect accumulates bounds");

      // Bitmap bits & dimension
      u8 bmi[40] = {};
      *(u32*)(bmi + 0) = 40; *(i32*)(bmi + 4) = 4; *(i32*)(bmi + 8) = 4;
      *(u16*)(bmi + 12) = 1; *(u16*)(bmi + 14) = 32;
      void* bits_ptr = nullptr;
      void* hbm = fn_CreateDIB(dc, bmi, 0, &bits_ptr, nullptr, 0);
      u32 pat[16]; for (int i = 0; i < 16; ++i) pat[i] = 0x11223300u + (u32)i;
      u32 got[16] = {};
      CHECK(hbm && fn_SetBmBits(hbm, sizeof(pat), pat) == (i32)sizeof(pat) &&
            fn_GetBmBits(hbm, sizeof(got), got) == (i32)sizeof(got) && got[15] == 0x1122330Fu,
            "SetBitmapBits / GetBitmapBits round-trip");
      i32 dim[2] = {};
      CHECK(fn_SetBmDim(hbm, 120, 80, nullptr) == 1 && fn_GetBmDim(hbm, dim) == 1 &&
            dim[0] == 120 && dim[1] == 80,
            "SetBitmapDimensionEx / GetBitmapDimensionEx round-trip");
      fn_DeleteObject(hbm);

      // 4. Functional tests for new gdiplus.dll APIs
      auto gp_FromHDC = (i32(TRT_GUEST_ABI*)(void*, void**))resolve_gdiplus("GdipCreateFromHDC");
      auto gp_DelGfx = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus("GdipDeleteGraphics");
      auto gp_SetPageScale = (i32(TRT_GUEST_ABI*)(void*, float))resolve_gdiplus("GdipSetPageScale");
      auto gp_GetPageScale = (i32(TRT_GUEST_ABI*)(void*, float*))resolve_gdiplus("GdipGetPageScale");
      auto gp_SetComp = (i32(TRT_GUEST_ABI*)(void*, i32))resolve_gdiplus("GdipSetCompositingMode");
      auto gp_GetComp = (i32(TRT_GUEST_ABI*)(void*, i32*))resolve_gdiplus("GdipGetCompositingMode");
      auto gp_CreateRgnRectI = (i32(TRT_GUEST_ABI*)(const i32*, void**))resolve_gdiplus("GdipCreateRegionRectI");
      auto gp_CombineRgnRectI = (i32(TRT_GUEST_ABI*)(void*, const i32*, i32))resolve_gdiplus("GdipCombineRegionRectI");
      auto gp_IsVisPtI = (i32(TRT_GUEST_ABI*)(void*, i32, i32, void*, i32*))resolve_gdiplus("GdipIsVisibleRegionPointI");
      auto gp_GetRgnBoundsI = (i32(TRT_GUEST_ABI*)(void*, void*, i32*))resolve_gdiplus("GdipGetRegionBoundsI");
      auto gp_DelRgn = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus("GdipDeleteRegion");
      auto gp_CreateMat = (i32(TRT_GUEST_ABI*)(void**))resolve_gdiplus("GdipCreateMatrix");
      auto gp_IsMatId = (i32(TRT_GUEST_ABI*)(void*, i32*))resolve_gdiplus("GdipIsMatrixIdentity");
      auto gp_IsMatInv = (i32(TRT_GUEST_ABI*)(void*, i32*))resolve_gdiplus("GdipIsMatrixInvertible");
      auto gp_ShearMat = (i32(TRT_GUEST_ABI*)(void*, float, float, i32))resolve_gdiplus("GdipShearMatrix");
      auto gp_DelMat = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus("GdipDeleteMatrix");
      auto gp_CreateBmpGfx = (i32(TRT_GUEST_ABI*)(i32, i32, void*, void**))resolve_gdiplus("GdipCreateBitmapFromGraphics");
      auto gp_SetPx = (i32(TRT_GUEST_ABI*)(void*, i32, i32, u32))resolve_gdiplus("GdipBitmapSetPixel");
      auto gp_GetPx = (i32(TRT_GUEST_ABI*)(void*, i32, i32, u32*))resolve_gdiplus("GdipBitmapGetPixel");
      auto gp_CloneAreaI = (i32(TRT_GUEST_ABI*)(i32, i32, i32, i32, i32, void*, void**))resolve_gdiplus("GdipCloneBitmapAreaI");
      auto gp_GetImgDim = (i32(TRT_GUEST_ABI*)(void*, float*, float*))resolve_gdiplus("GdipGetImageDimension");
      auto gp_DispImg = (i32(TRT_GUEST_ABI*)(void*))resolve_gdiplus("GdipDisposeImage");

      void* gfx = nullptr;
      CHECK(gp_FromHDC(dc, &gfx) == 0 && gfx, "Lane5 gdiplus: GdipCreateFromHDC");
      float sc = 0.0f; i32 cm = -1;
      CHECK(gp_SetPageScale(gfx, 2.5f) == 0 && gp_GetPageScale(gfx, &sc) == 0 && sc == 2.5f,
            "GdipSetPageScale / GdipGetPageScale round-trip");
      CHECK(gp_SetComp(gfx, 1) == 0 && gp_GetComp(gfx, &cm) == 0 && cm == 1,
            "GdipSetCompositingMode / GdipGetCompositingMode round-trip");

      void* rgn = nullptr;
      i32 rc1[4] = {10, 10, 50, 50}, rc2[4] = {30, 20, 40, 40}, rb[4] = {};
      i32 vis1 = 0, vis2 = 0;
      CHECK(gp_CreateRgnRectI(rc1, &rgn) == 0 && rgn, "GdipCreateRegionRectI");
      CHECK(gp_CombineRgnRectI(rgn, rc2, 1) == 0, "GdipCombineRegionRectI Intersect");
      CHECK(gp_GetRgnBoundsI(rgn, gfx, rb) == 0 && rb[0] == 30 && rb[1] == 20 && rb[2] == 30 && rb[3] == 40,
            "GdipGetRegionBoundsI returns intersected rect");
      CHECK(gp_IsVisPtI(rgn, 35, 25, gfx, &vis1) == 0 && vis1 == 1 &&
            gp_IsVisPtI(rgn, 5, 5, gfx, &vis2) == 0 && vis2 == 0,
            "GdipIsVisibleRegionPointI tests region membership");
      gp_DelRgn(rgn);

      void* mat = nullptr; i32 is_id = 0, is_inv = 0;
      CHECK(gp_CreateMat(&mat) == 0 && gp_IsMatId(mat, &is_id) == 0 && is_id == 1 &&
            gp_IsMatInv(mat, &is_inv) == 0 && is_inv == 1,
            "GdipIsMatrixIdentity / GdipIsMatrixInvertible on identity");
      CHECK(gp_ShearMat(mat, 1.0f, 0.0f, 0) == 0 && gp_IsMatId(mat, &is_id) == 0 && is_id == 0,
            "GdipShearMatrix mutates matrix away from identity");
      gp_DelMat(mat);

      void* bmp1 = nullptr; void* bmp2 = nullptr;
      CHECK(gp_CreateBmpGfx(8, 8, gfx, &bmp1) == 0 && bmp1, "GdipCreateBitmapFromGraphics");
      gp_SetPx(bmp1, 3, 4, 0xFFAABBCCu);
      CHECK(gp_CloneAreaI(2, 2, 4, 4, 0x26200Au, bmp1, &bmp2) == 0 && bmp2, "GdipCloneBitmapAreaI");
      u32 cpx = 0; float iw = 0, ih = 0;
      CHECK(gp_GetPx(bmp2, 1, 2, &cpx) == 0 && cpx == 0xFFAABBCCu &&
            gp_GetImgDim(bmp2, &iw, &ih) == 0 && iw == 4.0f && ih == 4.0f,
            "GdipCloneBitmapAreaI preserves sub-rectangle pixels and dimensions");
      gp_DispImg(bmp2); gp_DispImg(bmp1);
      gp_DelGfx(gfx);
      fn_DeleteDC(dc);
    }
  }

  // ---- R17 gdi honesty slice: MaskBlt/PlgBlt/FloodFill/AngleArc/ArcTo/
  // PolyDraw/CreateEllipticRgnIndirect real; metafile/printer/ICM named --
  {
    static const char* k_r17[] = {
        "MaskBlt", "PlgBlt", "FloodFill", "ExtFloodFill", "AngleArc",
        "ArcTo", "PolyDraw", "CreateEllipticRgnIndirect",
        "TabbedTextOutA", "TabbedTextOutW", "GetTabbedTextExtentA",
        "GetTabbedTextExtentW", "PolyTextOutA", "PolyTextOutW",
        "CreateMetaFileA", "CreateMetaFileW", "CloseMetaFile",
        "DeleteMetaFile", "GetMetaFileA", "GetMetaFileW", "PlayMetaFile",
        "EnumMetaFile", "GetMetaFileBitsEx", "SetMetaFileBitsEx",
        "CreateEnhMetaFileA", "CreateEnhMetaFileW", "CloseEnhMetaFile",
        "DeleteEnhMetaFile", "GetEnhMetaFileA", "GetEnhMetaFileW",
        "CopyEnhMetaFileA", "CopyEnhMetaFileW", "PlayEnhMetaFile",
        "EnumEnhMetaFile", "GetEnhMetaFileBits", "SetEnhMetaFileBits",
        "GetEnhMetaFileHeader", "GetEnhMetaFileDescriptionA",
        "GetEnhMetaFileDescriptionW", "GetEnhMetaFilePaletteEntries",
        "GetWinMetaFileBits", "SetWinMetaFileBits", "StartDocA", "StartDocW",
        "StartPage", "EndPage", "EndDoc", "AbortDoc", "SetAbortProc",
        "ResetDCA", "ResetDCW", "CreateColorSpaceA", "CreateColorSpaceW",
        "DeleteColorSpace", "SetColorSpace", "GetColorSpace",
        "GetLogColorSpaceA", "GetLogColorSpaceW", "CheckColorsInGamut",
        "EnumICMProfilesA", "EnumICMProfilesW", "UpdateICMRegKeyA",
        "UpdateICMRegKeyW", "SetICMProfileA", "SetICMProfileW",
        "ColorMatchToTarget", "TranslateBitmapBits",
    };
    int r17_resolved = 0;
    for (const char* name : k_r17)
      if (resolve_gdi(name)) ++r17_resolved;
    CHECK(r17_resolved == (int)(sizeof(k_r17) / sizeof(k_r17[0])),
          "R17: all 67 gdi honesty exports resolve");

    using fn_dc1 = void*(TRT_GUEST_ABI*)(void*);
    using fn_i1 = int(TRT_GUEST_ABI*)(void*);
    using fn_sel = void*(TRT_GUEST_ABI*)(void*, void*);
    using fn_brush = void*(TRT_GUEST_ABI*)(u32);
    using fn_pen = void*(TRT_GUEST_ABI*)(int, int, u32);
    using fn_pat = int(TRT_GUEST_ABI*)(void*, int, int, int, int, u32);
    using fn_pix = u32(TRT_GUEST_ABI*)(void*, int, int);
    using fn_rect = int(TRT_GUEST_ABI*)(void*, int, int, int, int);
    using fn_move = int(TRT_GUEST_ABI*)(void*, int, int, void*);
    using fn_cur = int(TRT_GUEST_ABI*)(void*, void*);
    auto ccdc = (fn_dc1)resolve_gdi("CreateCompatibleDC");
    auto deldc = (fn_i1)resolve_gdi("DeleteDC");
    auto sel = (fn_sel)resolve_gdi("SelectObject");
    auto mkbrush = (fn_brush)resolve_gdi("CreateSolidBrush");
    auto mkpen = (fn_pen)resolve_gdi("CreatePen");
    auto patblt = (fn_pat)resolve_gdi("PatBlt");
    auto getpix = (fn_pix)resolve_gdi("GetPixel");
    auto rect = (fn_rect)resolve_gdi("Rectangle");
    auto moveto = (fn_move)resolve_gdi("MoveToEx");
    auto getcur = (fn_cur)resolve_gdi("GetCurrentPositionEx");
    void* dc = ccdc(nullptr);
    CHECK(dc != nullptr, "R17: memory DC for the honesty slice");
    if (dc) {
      const u32 kWhite = 0x00FFFFFFu, kBlack = 0x00000000u;
      const u32 kRed = 0x000000FFu, kGreen = 0x0000FF00u, kBlue = 0x00FF0000u;
      sel(dc, mkbrush(kWhite));
      patblt(dc, 0, 0, 1400, 700, 0x00F00021u);  // PATCOPY white

      // MaskBlt: mask bit 1 -> SRCCOPY, bit 0 -> DSTCOPY (unchanged).
      void* src = ccdc(nullptr);
      sel(src, mkbrush(kBlack));
      patblt(src, 0, 0, 16, 16, 0x00F00021u);
      u8 mask_bits[16 * 4] = {};
      for (int y = 0; y < 16; ++y) mask_bits[y * 4] = 0xFF;  // left half
      using fn_bmp = void*(TRT_GUEST_ABI*)(int, int, u32, u32, const void*);
      auto mkbmp = (fn_bmp)resolve_gdi("CreateBitmap");
      void* mask = mkbmp(16, 16, 1, 1, mask_bits);
      using fn_maskblt = int(TRT_GUEST_ABI*)(void*, int, int, int, int, void*,
                                             int, int, void*, int, int, u32);
      auto maskblt = (fn_maskblt)resolve_gdi("MaskBlt");
      CHECK(maskblt(dc, 10, 10, 16, 16, src, 0, 0, mask, 0, 0, 0xAACC0020u) == 1,
            "MaskBlt MAKEROP4(SRCCOPY,DSTCOPY) returns TRUE");
      CHECK(getpix(dc, 12, 12) == kBlack && getpix(dc, 22, 12) == kWhite,
            "MaskBlt copied where the mask bit is 1, left dest where 0");
      CHECK(maskblt(dc, 40, 10, 16, 16, src, 0, 0, mask, 0, 0, 0x12345678u) == 0 &&
                getpix(dc, 42, 12) == kWhite,
            "MaskBlt unsupported ROP4 -> FALSE and draws nothing");
      void* color_bmp = mkbmp(16, 16, 1, 32, nullptr);
      CHECK(maskblt(dc, 40, 10, 16, 16, src, 0, 0, color_bmp, 0, 0,
                    0xAACC0020u) == 0,
            "MaskBlt non-monochrome mask -> FALSE (named)");

      // PlgBlt: 20x20 red source scaled onto a 40x40 parallelogram.
      sel(src, mkbrush(kRed));
      patblt(src, 0, 0, 20, 20, 0x00F00021u);
      using fn_plg = int(TRT_GUEST_ABI*)(void*, const void*, void*, int, int,
                                         int, int, void*, int, int);
      auto plgblt = (fn_plg)resolve_gdi("PlgBlt");
      i32 plg_pts[6] = {100, 100, 140, 100, 100, 140};
      CHECK(plgblt(dc, plg_pts, src, 0, 0, 20, 20, nullptr, 0, 0) == 1,
            "PlgBlt returns TRUE");
      CHECK(getpix(dc, 110, 110) == kRed && getpix(dc, 145, 145) == kWhite,
            "PlgBlt mapped the source onto the parallelogram only");
      i32 flat_pts[6] = {200, 100, 240, 100, 280, 100};
      CHECK(plgblt(dc, flat_pts, src, 0, 0, 20, 20, nullptr, 0, 0) == 0,
            "PlgBlt degenerate parallelogram -> FALSE (named)");
      deldc(src);

      // FloodFill (border) then ExtFloodFill (surface).
      sel(dc, mkbrush(kBlack));
      sel(dc, mkpen(0, 1, kBlack));
      rect(dc, 200, 200, 260, 260);
      sel(dc, mkbrush(kWhite));
      rect(dc, 205, 205, 255, 255);
      sel(dc, mkbrush(kGreen));
      using fn_flood = int(TRT_GUEST_ABI*)(void*, int, int, u32);
      using fn_extflood = int(TRT_GUEST_ABI*)(void*, int, int, u32, u32);
      auto flood = (fn_flood)resolve_gdi("FloodFill");
      auto extflood = (fn_extflood)resolve_gdi("ExtFloodFill");
      CHECK(flood(dc, 220, 220, kBlack) == 1,
            "FloodFill inside the frame returns TRUE");
      CHECK(getpix(dc, 230, 230) == kGreen && getpix(dc, 202, 202) == kBlack &&
                getpix(dc, 280, 230) == kWhite,
            "FloodFill filled to the boundary colour and no further");
      CHECK(flood(dc, 202, 202, kBlack) == 0,
            "FloodFill seed on the boundary -> FALSE");
      sel(dc, mkbrush(kBlue));
      CHECK(extflood(dc, 230, 230, kGreen, 1) == 1 &&
                getpix(dc, 230, 230) == kBlue,
            "ExtFloodFill FLOODFILLSURFACE replaced the green run");
      CHECK(extflood(dc, 230, 230, kBlue, 7) == 0,
            "ExtFloodFill bad type -> FALSE (named)");

      // AngleArc: line from current pos, arc, current pos at the arc end.
      sel(dc, mkpen(0, 1, kRed));
      moveto(dc, 300, 300, nullptr);
      using fn_angle = int(TRT_GUEST_ABI*)(void*, int, int, u32, float, float);
      auto anglearc = (fn_angle)resolve_gdi("AngleArc");
      CHECK(anglearc(dc, 340, 300, 40, 0.0f, 90.0f) == 1,
            "AngleArc returns TRUE");
      i32 cur[2] = {-1, -1};
      getcur(dc, cur);
      CHECK(cur[0] == 340 && cur[1] == 260,
            "AngleArc left the current position at the arc end (340,260)");
      bool arc_ink = false;
      for (int y = 262; y < 290 && !arc_ink; ++y)
        for (int x = 352; x < 382 && !arc_ink; ++x)
          if (getpix(dc, x, y) == kRed) arc_ink = true;
      CHECK(arc_ink && getpix(dc, 320, 300) == kRed,
            "AngleArc drew the joining line and the quarter arc");

      // ArcTo: line to the arc start, arc, current pos at the arc end.
      moveto(dc, 400, 400, nullptr);
      using fn_arcto = int(TRT_GUEST_ABI*)(void*, int, int, int, int, int, int,
                                           int, int);
      auto arcto = (fn_arcto)resolve_gdi("ArcTo");
      CHECK(arcto(dc, 420, 380, 500, 460, 420, 420, 500, 420) == 1,
            "ArcTo returns TRUE");
      getcur(dc, cur);
      CHECK(cur[0] == 500 && cur[1] == 420,
            "ArcTo left the current position at the arc end (500,420)");

      // PolyDraw: moveto/lineto/closefigure, plus a bad-type rejection.
      i32 pd_pts[6] = {550, 100, 600, 100, 600, 150};
      u8 pd_types[3] = {6, 2, 3};  // MOVETO, LINETO, LINETO|CLOSEFIGURE
      using fn_polydraw = int(TRT_GUEST_ABI*)(void*, const void*, const u8*, int);
      auto polydraw = (fn_polydraw)resolve_gdi("PolyDraw");
      CHECK(polydraw(dc, pd_pts, pd_types, 3) == 1, "PolyDraw returns TRUE");
      CHECK(getpix(dc, 575, 100) == kRed && getpix(dc, 600, 125) == kRed,
            "PolyDraw drew the figure segments");
      u8 bad_types[2] = {6, 99};
      CHECK(polydraw(dc, pd_pts, bad_types, 2) == 0,
            "PolyDraw unknown point type -> FALSE (named)");

      // Shaped regions: ellipse indirect, polygon, combine honesty.
      using fn_rgn_ind = void*(TRT_GUEST_ABI*)(const void*);
      using fn_ptin = int(TRT_GUEST_ABI*)(void*, int, int);
      using fn_rgnbox = int(TRT_GUEST_ABI*)(void*, void*);
      using fn_rectin = int(TRT_GUEST_ABI*)(void*, const void*);
      using fn_fillrgn = int(TRT_GUEST_ABI*)(void*, void*, void*);
      using fn_combine = int(TRT_GUEST_ABI*)(void*, void*, void*, int);
      auto ell_ind = (fn_rgn_ind)resolve_gdi("CreateEllipticRgnIndirect");
      auto ptin = (fn_ptin)resolve_gdi("PtInRegion");
      auto rgnbox = (fn_rgnbox)resolve_gdi("GetRgnBox");
      auto rectin = (fn_rectin)resolve_gdi("RectInRegion");
      auto fillrgn = (fn_fillrgn)resolve_gdi("FillRgn");
      auto combine = (fn_combine)resolve_gdi("CombineRgn");
      i32 ell_rect[4] = {700, 100, 780, 180};
      void* ell = ell_ind(ell_rect);
      i32 box[4] = {};
      CHECK(ell && ptin(ell, 740, 140) == 1 && ptin(ell, 702, 102) == 0,
            "CreateEllipticRgnIndirect: centre in, corner out (real ellipse)");
      CHECK(rgnbox(ell, box) == 3 && box[0] == 700 && box[2] == 780,
            "GetRgnBox shaped region -> COMPLEXREGION with bounds");
      i32 corner_rect[4] = {700, 100, 710, 110};
      CHECK(rectin(ell, corner_rect) == 0,
            "RectInRegion ellipse corner rect -> 0 (not bounding-box)");
      CHECK(ell_ind(nullptr) == nullptr,
            "CreateEllipticRgnIndirect(NULL) -> NULL (named)");
      void* green_brush = mkbrush(kGreen);
      CHECK(fillrgn(dc, ell, green_brush) == 1 &&
                getpix(dc, 740, 140) == kGreen &&
                getpix(dc, 702, 102) == kWhite,
            "FillRgn filled the ellipse, not its bounding box");
      using fn_polyrgn = void*(TRT_GUEST_ABI*)(const void*, int, int);
      auto polyrgn = (fn_polyrgn)resolve_gdi("CreatePolygonRgn");
      i32 tri[6] = {850, 100, 930, 100, 850, 180};
      void* tri_rgn = polyrgn(tri, 3, 1);
      CHECK(tri_rgn && ptin(tri_rgn, 860, 110) == 1 &&
                ptin(tri_rgn, 920, 170) == 0,
            "CreatePolygonRgn is a real triangle, not empty/bounding-box");
      using fn_rectrgn = void*(TRT_GUEST_ABI*)(int, int, int, int);
      auto rectrgn = (fn_rectrgn)resolve_gdi("CreateRectRgn");
      void* dst_rgn = rectrgn(0, 0, 0, 0);
      void* other = rectrgn(10, 10, 20, 20);
      CHECK(combine(dst_rgn, ell, other, 3) == 3 &&
                ptin(dst_rgn, 740, 140) == 1 && ptin(dst_rgn, 15, 15) == 1 &&
                ptin(dst_rgn, 702, 102) == 0,
            "CombineRgn RGN_XOR ellipse+rect is exact (COMPLEX)");
      CHECK(combine(dst_rgn, ell, nullptr, 5) == 3 &&
                ptin(dst_rgn, 702, 102) == 0 && ptin(dst_rgn, 740, 140) == 1,
            "CombineRgn RGN_COPY carries the ellipse shape");

      // SelectClipRgn with a shaped region clips to the shape.
      i32 clip_rect[4] = {1100, 100, 1180, 180};
      void* clip_ell = ell_ind(clip_rect);
      using fn_selclip = int(TRT_GUEST_ABI*)(void*, void*);
      auto selclip = (fn_selclip)resolve_gdi("SelectClipRgn");
      CHECK(selclip(dc, clip_ell) == 3, "SelectClipRgn ellipse -> COMPLEX");
      sel(dc, mkbrush(kBlack));
      patblt(dc, 1100, 100, 80, 80, 0x00F00021u);
      CHECK(getpix(dc, 1140, 140) == kBlack && getpix(dc, 1102, 102) == kWhite,
            "shaped clip kept the ellipse inside, rejected the corner");
      selclip(dc, nullptr);

      // CreateDC / pattern brush / pen-indirect / gamma / ICM honesty.
      using fn_createdc = void*(TRT_GUEST_ABI*)(const char*, const char*,
                                                const char*, const void*);
      auto createdca = (fn_createdc)resolve_gdi("CreateDCA");
      void* disp = createdca("DISPLAY", nullptr, nullptr, nullptr);
      CHECK(disp != nullptr, "CreateDCA(DISPLAY) is real");
      if (disp) deldc(disp);
      CHECK(createdca("WINSPOOL", "Printer", nullptr, nullptr) == nullptr,
            "CreateDCA(WINSPOOL, printer) -> NULL (no printer, named)");
      using fn_h1 = void*(TRT_GUEST_ABI*)(void*);
      auto patbrush = (fn_h1)resolve_gdi("CreatePatternBrush");
      CHECK(patbrush(mask) == nullptr,
            "CreatePatternBrush -> NULL (not a fake black brush)");
      using fn_ind = void*(TRT_GUEST_ABI*)(const void*);
      auto brush_ind = (fn_ind)resolve_gdi("CreateBrushIndirect");
      u32 hatch[4] = {2, kRed, 0, 0};  // BS_HATCHED
      CHECK(brush_ind(hatch) == nullptr,
            "CreateBrushIndirect(BS_HATCHED) -> NULL (named)");
      auto pen_ind = (fn_ind)resolve_gdi("CreatePenIndirect");
      u32 logpen[4] = {0, 1, 0, kBlue};
      void* blue_pen = pen_ind(logpen);
      sel(dc, blue_pen);
      moveto(dc, 1000, 300, nullptr);
      using fn_lineto = int(TRT_GUEST_ABI*)(void*, int, int);
      auto lineto = (fn_lineto)resolve_gdi("LineTo");
      lineto(dc, 1050, 300);
      CHECK(blue_pen && getpix(dc, 1025, 300) == kBlue,
            "CreatePenIndirect kept the LOGPEN colour (blue line)");
      using fn_gamma = int(TRT_GUEST_ABI*)(void*, void*);
      auto setgamma = (fn_gamma)resolve_gdi("SetDeviceGammaRamp");
      u16 ramp[768] = {};
      CHECK(setgamma(dc, ramp) == 0,
            "SetDeviceGammaRamp -> FALSE (named, was fake TRUE)");
      using fn_icmmode = int(TRT_GUEST_ABI*)(void*, int);
      auto seticm = (fn_icmmode)resolve_gdi("SetICMMode");
      CHECK(seticm(dc, 3) == 2 && seticm(dc, 1) == 0,
            "SetICMMode query -> ICM_OFF; ICM_ON -> 0 (no ICM, named)");

      // Metafile / printer / ICM named failures.
      using fn_null1 = void*(TRT_GUEST_ABI*)(const void*);
      using fn_emf = void*(TRT_GUEST_ABI*)(void*, const void*, const void*,
                                           const void*);
      auto create_emf = (fn_emf)resolve_gdi("CreateEnhMetaFileW");
      void* emf_dc = create_emf(dc, nullptr, nullptr, nullptr);
      CHECK(emf_dc != nullptr,
            "CreateEnhMetaFileW returns a recording DC (real metafiles)");
      if (emf_dc) {
        using fn_close1 = void*(TRT_GUEST_ABI*)(void*);
        auto close_emf0 = (fn_close1)resolve_gdi("CloseEnhMetaFile");
        auto delete_emf0 = (fn_i1)resolve_gdi("DeleteEnhMetaFile");
        void* hemf0 = close_emf0(emf_dc);
        CHECK(hemf0 != nullptr && delete_emf0(hemf0) == 1,
              "empty EMF closes and deletes cleanly");
      }
      using fn_doc = int(TRT_GUEST_ABI*)(void*, const void*);
      auto startdoc = (fn_doc)resolve_gdi("StartDocW");
      auto startpage = (fn_i1)resolve_gdi("StartPage");
      CHECK(startdoc(dc, nullptr) == -1 && startpage(dc) == -1,
            "StartDocW/StartPage -> SP_ERROR (no printer, named)");
      auto create_cs = (fn_null1)resolve_gdi("CreateColorSpaceW");
      CHECK(create_cs(nullptr) == nullptr,
            "CreateColorSpaceW -> NULL (no ICM, named)");

      // Tabbed + poly text.
      using fn_tabext = u32(TRT_GUEST_ABI*)(void*, const char*, int, int,
                                            const int*);
      auto tabext = (fn_tabext)resolve_gdi("GetTabbedTextExtentA");
      const u32 one = tabext(dc, "A", 1, 0, nullptr) & 0xFFFFu;
      const u32 tabbed = tabext(dc, "A\tB", 3, 0, nullptr) & 0xFFFFu;
      CHECK(one > 0 && tabbed == 9 * one,
            "GetTabbedTextExtentA tab advances to the 8-cell stop");
      using fn_tabout = int(TRT_GUEST_ABI*)(void*, int, int, const char*, int,
                                            int, const int*, int);
      auto tabout = (fn_tabout)resolve_gdi("TabbedTextOutA");
      sel(dc, mkbrush(kWhite));
      CHECK(tabout(dc, 100, 400, "A\tB", 3, 0, nullptr, 100) > 0,
            "TabbedTextOutA draws and returns the packed size");
      u8 poly[56] = {};
      *(i32*)(poly + 0) = 300;
      *(i32*)(poly + 4) = 400;
      *(u32*)(poly + 8) = 2;
      *(const char**)(poly + 16) = "Hi";
      using fn_polytext = int(TRT_GUEST_ABI*)(void*, const void*, int);
      auto polytext = (fn_polytext)resolve_gdi("PolyTextOutA");
      CHECK(polytext(dc, poly, 1) == 1, "PolyTextOutA draws its array");
      bool text_ink = false;
      for (int y = 400; y < 440 && !text_ink; ++y)
        for (int x = 300; x < 360 && !text_ink; ++x)
          if (getpix(dc, x, y) != kWhite) text_ink = true;
      CHECK(text_ink, "PolyTextOutA left glyph pixels on the surface");

      // ---- region algebra: exact rectilinear boolean ops ------------------
      {
        using fn_i2 = int(TRT_GUEST_ABI*)(void*, void*);
        using fn_offrgn = int(TRT_GUEST_ABI*)(void*, int, int);
        using fn_setrect = int(TRT_GUEST_ABI*)(void*, int, int, int, int);
        using fn_rrgn = void*(TRT_GUEST_ABI*)(int, int, int, int, int, int);
        using fn_polypoly = void*(TRT_GUEST_ABI*)(const void*, const int*, int, int);
        using fn_rgndata = u32(TRT_GUEST_ABI*)(void*, u32, void*);
        using fn_extrgn = void*(TRT_GUEST_ABI*)(const void*, u32, const void*);
        using fn_extclip = int(TRT_GUEST_ABI*)(void*, void*, int);
        using fn_getclip = int(TRT_GUEST_ABI*)(void*, void*);
        using fn_offclip = int(TRT_GUEST_ABI*)(void*, int, int);
        using fn_framergn = int(TRT_GUEST_ABI*)(void*, void*, void*, int, int);
        auto delobj2 = (fn_i1)resolve_gdi("DeleteObject");
        auto equalrgn = (fn_i2)resolve_gdi("EqualRgn");
        auto offsetrgn = (fn_offrgn)resolve_gdi("OffsetRgn");
        auto setrectrgn = (fn_setrect)resolve_gdi("SetRectRgn");
        auto roundrgn = (fn_rrgn)resolve_gdi("CreateRoundRectRgn");
        auto polypolyrgn = (fn_polypoly)resolve_gdi("CreatePolyPolygonRgn");
        auto getrgndata = (fn_rgndata)resolve_gdi("GetRegionData");
        auto extcreatergn = (fn_extrgn)resolve_gdi("ExtCreateRegion");
        auto extselclip = (fn_extclip)resolve_gdi("ExtSelectClipRgn");
        auto getcliprgn = (fn_getclip)resolve_gdi("GetClipRgn");
        auto offsetcliprgn = (fn_offclip)resolve_gdi("OffsetClipRgn");
        auto framergn = (fn_framergn)resolve_gdi("FrameRgn");
        auto invertrgn = (fn_fillrgn)resolve_gdi("InvertRgn");
        auto paintrgn = (fn_i2)resolve_gdi("PaintRgn");

        void* ra = rectrgn(0, 0, 100, 100);
        void* rb = rectrgn(50, 50, 150, 150);
        void* rd = rectrgn(0, 0, 0, 0);
        CHECK(combine(rd, ra, rb, 1) == 2 && ptin(rd, 75, 75) == 1 &&
                  ptin(rd, 25, 25) == 0 && ptin(rd, 125, 125) == 0,
              "CombineRgn AND is the exact intersection (SIMPLE)");
        CHECK(combine(rd, ra, rb, 2) == 3 && ptin(rd, 25, 25) == 1 &&
                  ptin(rd, 125, 125) == 1 && ptin(rd, 125, 25) == 0,
              "CombineRgn OR is the exact union, not the bounding box");
        CHECK(combine(rd, ra, rb, 3) == 3 && ptin(rd, 75, 75) == 0 &&
                  ptin(rd, 25, 25) == 1 && ptin(rd, 125, 125) == 1,
              "CombineRgn XOR excludes the overlap");
        CHECK(combine(rd, ra, rb, 4) == 3 && ptin(rd, 75, 75) == 0 &&
                  ptin(rd, 25, 25) == 1 && ptin(rd, 125, 125) == 0,
              "CombineRgn DIFF subtracts the overlap");
        i32 dbox[4] = {};
        CHECK(rgnbox(rd, dbox) == 3 && dbox[0] == 0 && dbox[2] == 100 &&
                  dbox[3] == 100,
              "GetRgnBox DIFF bounds stay with the minuend");
        CHECK(combine(rd, ra, rb, 99) == 0 && ptin(rd, 25, 25) == 1,
              "CombineRgn invalid mode -> ERROR, destination unchanged");
        CHECK(combine(rd, ra, ra, 4) == 1,
              "CombineRgn A-A -> NULLREGION (truthful type)");
        void* ra2 = rectrgn(0, 0, 100, 100);
        CHECK(equalrgn(ra, ra2) == 1 && equalrgn(ra, rb) == 0,
              "EqualRgn compares pixel sets");
        CHECK(offsetrgn(ra2, 500, 300) == 2 && ptin(ra2, 550, 350) == 1 &&
                  ptin(ra2, 50, 50) == 0,
              "OffsetRgn moves the region");
        CHECK(setrectrgn(ra2, 0, 0, 10, 10) == 1 && ptin(ra2, 5, 5) == 1 &&
                  ptin(ra2, 50, 50) == 0,
              "SetRectRgn replaces the region");
        void* rr = roundrgn(0, 0, 100, 100, 40, 40);
        CHECK(rr && ptin(rr, 50, 50) == 1 && ptin(rr, 2, 2) == 0 &&
                  ptin(rr, 50, 2) == 1,
              "CreateRoundRectRgn rounds the corners");
        i32 pp_pts[16] = {0, 0, 40, 0, 40, 40, 0, 40,
                          100, 0, 140, 0, 140, 40, 100, 40};
        i32 pp_counts[2] = {4, 4};
        void* pp = polypolyrgn(pp_pts, pp_counts, 2, 1);
        CHECK(pp && ptin(pp, 20, 20) == 1 && ptin(pp, 120, 20) == 1 &&
                  ptin(pp, 70, 20) == 0 && rgnbox(pp, dbox) == 3,
              "CreatePolyPolygonRgn keeps both squares and the gap");
        // >128-point polygon (old cap) now works.
        static i32 big_pts[400];
        for (int i = 0; i < 200; ++i) {
          const double a = i * 6.283185307179586 / 200.0;
          big_pts[i * 2] = 500 + (int)(100.0 * cos(a));
          big_pts[i * 2 + 1] = 500 + (int)(100.0 * sin(a));
        }
        void* big = polyrgn(big_pts, 200, 1);
        CHECK(big && ptin(big, 500, 500) == 1 && ptin(big, 405, 405) == 0,
              "CreatePolygonRgn accepts 200 points (no 128 cap)");
        // GetRegionData <-> ExtCreateRegion round-trip.
        void* two = rectrgn(0, 0, 0, 0);
        void* sq1 = rectrgn(0, 0, 40, 40);
        void* sq2 = rectrgn(100, 0, 140, 40);
        combine(two, sq1, sq2, 2);
        u8 rdata[32 + 8 * 16] = {};
        const u32 need = getrgndata(two, 0, nullptr);
        CHECK(need == 32 + 2 * 16 &&
                  getrgndata(two, sizeof(rdata), rdata) == need &&
                  *(u32*)(rdata + 8) == 2,
              "GetRegionData reports both rects of a complex region");
        void* two2 = extcreatergn(nullptr, need, rdata);
        CHECK(two2 && equalrgn(two, two2) == 1,
              "ExtCreateRegion rebuilds the exact region");

        // Clip truthfulness against the raster.
        void* dc2 = ccdc(nullptr);
        sel(dc2, mkbrush(kWhite));
        patblt(dc2, 0, 0, 800, 600, 0x00F00021u);
        void* csq1 = rectrgn(200, 200, 260, 260);
        void* csq2 = rectrgn(320, 200, 380, 260);
        void* cor = rectrgn(0, 0, 0, 0);
        combine(cor, csq1, csq2, 2);
        CHECK(selclip(dc2, cor) == 3, "SelectClipRgn complex -> COMPLEX");
        sel(dc2, mkbrush(kBlack));
        patblt(dc2, 200, 200, 180, 60, 0x00F00021u);
        CHECK(getpix(dc2, 230, 230) == kBlack &&
                  getpix(dc2, 350, 230) == kBlack &&
                  getpix(dc2, 290, 230) == kWhite,
              "complex clip paints both squares, not the gap");
        void* clipback = rectrgn(0, 0, 0, 0);
        CHECK(getcliprgn(dc2, clipback) == 1 && equalrgn(clipback, cor) == 1,
              "GetClipRgn returns the exact complex clip");
        CHECK(offsetcliprgn(dc2, 0, 100) == 3, "OffsetClipRgn keeps COMPLEX");
        sel(dc2, mkbrush(kRed));
        patblt(dc2, 200, 300, 180, 60, 0x00F00021u);
        CHECK(getpix(dc2, 230, 330) == kRed &&
                  getpix(dc2, 290, 330) == kWhite,
              "OffsetClipRgn shifted the shaped mask");
        // SelectObject(region) is SelectClipRgn.
        void* osq = rectrgn(500, 200, 560, 260);
        CHECK(sel(dc2, osq) == (void*)(uintptr_t)2,
              "SelectObject(region) returns SIMPLEREGION");
        sel(dc2, mkbrush(kBlue));
        patblt(dc2, 480, 180, 120, 100, 0x00F00021u);
        CHECK(getpix(dc2, 530, 230) == kBlue &&
                  getpix(dc2, 490, 190) == kWhite,
              "SelectObject(region) clipped the paint");
        // ExtSelectClipRgn XOR with a shaped operand.
        void* xsq = rectrgn(530, 200, 590, 260);
        CHECK(extselclip(dc2, xsq, 3) == 3, "ExtSelectClipRgn XOR -> COMPLEX");
        sel(dc2, mkbrush(kGreen));
        patblt(dc2, 500, 200, 90, 60, 0x00F00021u);
        CHECK(getpix(dc2, 515, 230) == kGreen &&
                  getpix(dc2, 545, 230) == kBlue &&
                  getpix(dc2, 575, 230) == kGreen,
              "ExtSelectClipRgn XOR cut the overlap out of the clip");
        selclip(dc2, nullptr);
        // FrameRgn / InvertRgn / PaintRgn pixels.
        void* fr = rectrgn(100, 400, 200, 500);
        void* red_brush = mkbrush(kRed);
        CHECK(framergn(dc2, fr, red_brush, 5, 5) == 1 &&
                  getpix(dc2, 102, 450) == kRed &&
                  getpix(dc2, 150, 450) == kWhite,
              "FrameRgn paints the border, not the interior");
        CHECK(invertrgn(dc2, fr, nullptr) == 1 &&
                  getpix(dc2, 150, 450) == kBlack,
              "InvertRgn inverts the interior");
        invertrgn(dc2, fr, nullptr);
        CHECK(getpix(dc2, 150, 450) == kWhite,
              "InvertRgn twice restores the pixels");
        sel(dc2, mkbrush(kGreen));
        CHECK(paintrgn(dc2, fr) == 1 && getpix(dc2, 150, 450) == kGreen,
              "PaintRgn fills with the selected brush");
        deldc(dc2);
        void* rgns[] = {ra, rb, rd, ra2, rr, pp, big, two, sq1, sq2, two2,
                        csq1, csq2, cor, clipback, osq, xsq, fr};
        for (void* h : rgns) delobj2(h);
      }

      // ---- metafiles: EMF record/playback round-trip ---------------------
      {
        using fn_emf_create = void*(TRT_GUEST_ABI*)(void*, const void*,
                                                     const void*, const void*);
        using fn_close = void*(TRT_GUEST_ABI*)(void*);
        using fn_play_emf = int(TRT_GUEST_ABI*)(void*, void*, const void*);
        using fn_bits = u32(TRT_GUEST_ABI*)(void*, u32, void*);
        using fn_setbits = void*(TRT_GUEST_ABI*)(u32, const void*);
        using fn_desc = u32(TRT_GUEST_ABI*)(void*, u32, void*);
        using fn_enum_emf = int(TRT_GUEST_ABI*)(void*, void*, void*, void*,
                                                const void*);
        auto create_emf2 = (fn_emf_create)resolve_gdi("CreateEnhMetaFileW");
        auto close_emf = (fn_close)resolve_gdi("CloseEnhMetaFile");
        auto delete_emf = (fn_i1)resolve_gdi("DeleteEnhMetaFile");
        auto play_emf = (fn_play_emf)resolve_gdi("PlayEnhMetaFile");
        auto get_bits = (fn_bits)resolve_gdi("GetEnhMetaFileBits");
        auto set_bits = (fn_setbits)resolve_gdi("SetEnhMetaFileBits");
        auto get_hdr = (fn_bits)resolve_gdi("GetEnhMetaFileHeader");
        auto get_desc = (fn_desc)resolve_gdi("GetEnhMetaFileDescriptionW");
        auto enum_emf = (fn_enum_emf)resolve_gdi("EnumEnhMetaFile");
        auto ellipse_fn = (fn_rect)resolve_gdi("Ellipse");
        using fn_textw = int(TRT_GUEST_ABI*)(void*, int, int, const u16*, int);
        auto textoutw = (fn_textw)resolve_gdi("TextOutW");

        const u16 desc[12] = {'T', 'e', 's', 't', 0, 'P', 'i', 'c', 0, 0, 0, 0};
        void* mdc = create_emf2(nullptr, nullptr, nullptr, desc);
        CHECK(mdc != nullptr, "CreateEnhMetaFileW returns a recording DC");
        sel(mdc, mkbrush(kRed));
        sel(mdc, mkpen(0, 1, kBlack));
        rect(mdc, 10, 10, 60, 60);
        sel(mdc, mkbrush(kGreen));
        ellipse_fn(mdc, 70, 10, 120, 60);
        const u16 hi[2] = {'H', 'i'};
        textoutw(mdc, 10, 70, hi, 2);
        void* hemf = close_emf(mdc);
        CHECK(hemf != nullptr, "CloseEnhMetaFile returns a handle");
        u8 hdr[128] = {};
        const u32 hdr_size = get_hdr(hemf, sizeof(hdr), hdr);
        CHECK(hdr_size >= 88 && *(u32*)(hdr + 40) == 0x464D4520u &&
                  *(u32*)(hdr + 52) >= 5,
              "GetEnhMetaFileHeader: EMF signature + record count");
        u16 desc_out[16] = {};
        CHECK(get_desc(hemf, 16, desc_out) == 10 && desc_out[0] == 'T' &&
                  desc_out[5] == 'P',
              "GetEnhMetaFileDescriptionW round-trips app/title");
        const u32 emf_size = get_bits(hemf, 0, nullptr);
        u8* emf_bytes = (u8*)malloc(emf_size);
        CHECK(emf_size > 88 && get_bits(hemf, emf_size, emf_bytes) == emf_size,
              "GetEnhMetaFileBits returns the stream");
        void* hemf2 = set_bits(emf_size, emf_bytes);
        CHECK(hemf2 != nullptr, "SetEnhMetaFileBits re-imports the stream");
        CHECK(set_bits(4, "junk") == nullptr,
              "SetEnhMetaFileBits garbage -> NULL (named)");

        void* dc3 = ccdc(nullptr);
        sel(dc3, mkbrush(kWhite));
        patblt(dc3, 0, 0, 400, 300, 0x00F00021u);
        i32 play_rect[4] = {10, 10, 120, 90};
        CHECK(play_emf(dc3, hemf2, play_rect) == 1,
              "PlayEnhMetaFile replays the recording");
        CHECK(getpix(dc3, 35, 35) == kRed && getpix(dc3, 95, 35) == kGreen &&
                  getpix(dc3, 72, 12) == kWhite,
              "EMF playback pixels: red rect, green ellipse, clean corner");
        bool emf_text = false;
        for (int y = 68; y < 92 && !emf_text; ++y)
          for (int x = 8; x < 40 && !emf_text; ++x)
            if (getpix(dc3, x, y) != kWhite) emf_text = true;
        CHECK(emf_text, "EMF playback drew the recorded text");
        CHECK(enum_emf(dc3, hemf, (void*)1, nullptr, play_rect) == 0,
              "EnumEnhMetaFile -> FALSE (5-arg callback, named)");
        // PlayEnhMetaFileRecord with a hand-built EMR_RECTANGLE.
        using fn_play_rec = int(TRT_GUEST_ABI*)(void*, void*, const void*, u32);
        auto play_emf_rec = (fn_play_rec)resolve_gdi("PlayEnhMetaFileRecord");
        CHECK(play_emf_rec != nullptr, "PlayEnhMetaFileRecord resolves");
        u32 emr_rect[6] = {43, 24, 200, 200, 239, 239};
        void* table[1] = {nullptr};
        sel(dc3, mkbrush(kBlue));
        CHECK(play_emf_rec(dc3, table, emr_rect, 1) == 1 &&
                  getpix(dc3, 220, 220) == kBlue,
              "PlayEnhMetaFileRecord plays one record");
        deldc(dc3);
        free(emf_bytes);
        CHECK(delete_emf(hemf) == 1 && delete_emf(hemf2) == 1 &&
                  delete_emf(hemf) == 0,
              "DeleteEnhMetaFile frees once, then FALSE");
      }

      // ---- metafiles: WMF record/playback round-trip ---------------------
      {
        using fn_mf_create = void*(TRT_GUEST_ABI*)(const void*);
        using fn_close = void*(TRT_GUEST_ABI*)(void*);
        using fn_play = int(TRT_GUEST_ABI*)(void*, void*);
        using fn_bits = u32(TRT_GUEST_ABI*)(void*, u32, void*);
        using fn_setbits = void*(TRT_GUEST_ABI*)(u32, const void*);
        using fn_copy = void*(TRT_GUEST_ABI*)(void*, const void*);
        auto create_mf = (fn_mf_create)resolve_gdi("CreateMetaFileW");
        auto close_mf = (fn_close)resolve_gdi("CloseMetaFile");
        auto delete_mf = (fn_i1)resolve_gdi("DeleteMetaFile");
        auto play_mf = (fn_play)resolve_gdi("PlayMetaFile");
        auto get_mbits = (fn_bits)resolve_gdi("GetMetaFileBitsEx");
        auto set_mbits = (fn_setbits)resolve_gdi("SetMetaFileBitsEx");
        auto copy_mf = (fn_copy)resolve_gdi("CopyMetaFileW");
        auto delete_emf2 = (fn_i1)resolve_gdi("DeleteEnhMetaFile");

        void* mdc = create_mf(nullptr);
        CHECK(mdc != nullptr, "CreateMetaFileW returns a recording DC");
        sel(mdc, mkbrush(kBlue));
        sel(mdc, mkpen(0, 1, kBlack));
        rect(mdc, 10, 10, 60, 60);
        void* fill_rgn = rectrgn(70, 10, 120, 60);
        fillrgn(mdc, fill_rgn, mkbrush(kRed));
        void* hmf = close_mf(mdc);
        CHECK(hmf != nullptr, "CloseMetaFile returns a handle");
        const u32 mf_size = get_mbits(hmf, 0, nullptr);
        u8* mf_bytes = (u8*)malloc(mf_size);
        CHECK(mf_size > 18 && get_mbits(hmf, mf_size, mf_bytes) == mf_size,
              "GetMetaFileBitsEx returns the stream");
        void* hmf2 = set_mbits(mf_size, mf_bytes);
        void* hmf3 = copy_mf(hmf, nullptr);
        CHECK(hmf2 && hmf3, "SetMetaFileBitsEx + CopyMetaFileW duplicate it");
        void* dc4 = ccdc(nullptr);
        sel(dc4, mkbrush(kWhite));
        patblt(dc4, 0, 0, 400, 300, 0x00F00021u);
        CHECK(play_mf(dc4, hmf2) == 1 && getpix(dc4, 35, 35) == kBlue &&
                  getpix(dc4, 95, 35) == kRed,
              "PlayMetaFile pixels: blue rect, red FillRgn");
        CHECK(delete_emf2(hmf) == 0,
              "DeleteEnhMetaFile on a WMF handle -> FALSE (type checked)");
        // File round-trip through a relative guest path.
        const u16 fname[16] = {'t','i','r','a','m','i','s','u','_','t','e','s','t','.','w','m'};
        u16 fname_z[17] = {};
        for (int i = 0; i < 16; ++i) fname_z[i] = fname[i];
        void* fdc = create_mf(fname_z);
        sel(fdc, mkbrush(kGreen));
        rect(fdc, 5, 5, 45, 45);
        void* fmf = close_mf(fdc);
        auto get_mf = (fn_mf_create)resolve_gdi("GetMetaFileW");
        void* gmf = get_mf(fname_z);
        CHECK(fmf && gmf, "metafile file written and re-opened");
        sel(dc4, mkbrush(kWhite));
        patblt(dc4, 0, 0, 200, 200, 0x00F00021u);
        CHECK(play_mf(dc4, gmf) == 1 && getpix(dc4, 25, 25) == kGreen,
              "file metafile plays back green");
        remove("tiramisu_test.wm");
        deldc(dc4);
        free(mf_bytes);
        CHECK(delete_mf(hmf) == 1 && delete_mf(hmf2) == 1 &&
                  delete_mf(hmf3) == 1 && delete_mf(fmf) == 1 &&
                  delete_mf(gmf) == 1,
              "DeleteMetaFile frees every WMF handle");
      }

      deldc(dc);
    }
  }


  // ---- fonts-ime-locale tests: enumeration truthfulness, metrics
  // consistency, fallback naming, AddFontResource from a real file ----
  {
    using fn_getdc2 = void*(TRT_GUEST_ABI*)(void*);
    using fn_enum_ex = int(TRT_GUEST_ABI*)(void*, void*, void*, i64, u32);
    using fn_enum_fam = int(TRT_GUEST_ABI*)(void*, const u16*, void*, i64);
    using fn_createfontw = void*(TRT_GUEST_ABI*)(int,int,int,int,int,u32,u32,
                                                 u32,u32,u32,u32,u32,u32,
                                                 const u16*);
    using fn_getobj2 = int(TRT_GUEST_ABI*)(void*, int, void*);
    using fn_textface = int(TRT_GUEST_ABI*)(void*, int, u16*);
    using fn_tm2 = int(TRT_GUEST_ABI*)(void*, void*);
    using fn_ext2 = int(TRT_GUEST_ABI*)(void*, const u16*, int, i32*);
    using fn_cw2 = int(TRT_GUEST_ABI*)(void*, u32, u32, i32*);
    using fn_addres = int(TRT_GUEST_ABI*)(const u16*);
    auto p_getdc = (fn_getdc2)resolve_gdi("GetDC");
    auto p_enumex = (fn_enum_ex)resolve_gdi("EnumFontFamiliesExW");
    auto p_enumfam = (fn_enum_fam)resolve_gdi("EnumFontFamiliesW");
    auto p_create = (fn_createfontw)resolve_gdi("CreateFontW");
    auto p_getobj = (fn_getobj2)resolve_gdi("GetObjectW");
    auto p_face = (fn_textface)resolve_gdi("GetTextFaceW");
    auto p_tm = (fn_tm2)resolve_gdi("GetTextMetricsW");
    auto p_ext = (fn_ext2)resolve_gdi("GetTextExtentPoint32W");
    auto p_cw = (fn_cw2)resolve_gdi("GetCharWidth32W");
    auto p_add = (fn_addres)resolve_gdi("AddFontResourceW");
    auto p_remove = (fn_addres)resolve_gdi("RemoveFontResourceW");
    using fn_sel2 = void*(TRT_GUEST_ABI*)(void*, void*);
    auto p_sel = (fn_sel2)resolve_gdi("SelectObject");
    CHECK(p_enumex && p_enumfam && p_create && p_face && p_add,
          "font enum/create/face/add exports resolve");
    if (p_getdc && p_enumex && p_create && p_sel) {
      void* dc = p_getdc(nullptr);
      // Enumeration actually calls back and lists the embedded face.
      struct enum_state { int count; bool saw_embedded; bool saw_testface; };
      enum_state st{0, false, false};
      auto cb = [](const void* elf, const void* ntm, u32 type,
                   i64 lp) __attribute__((ms_abi)) -> int {
        auto* st = (enum_state*)(uintptr_t)lp;
        ++st->count;
        const u16* face = (const u16*)((const u8*)elf + 28);
        char narrow[64] = {};
        for (int i = 0; i < 31 && face[i]; ++i) narrow[i] = (char)face[i];
        if (strcmp(narrow, "DejaVu Sans Mono") == 0) st->saw_embedded = true;
        if (strcmp(narrow, "TestFace") == 0) st->saw_testface = true;
        (void)ntm; (void)type;
        return 1;
      };
      using cb_t = int(TRT_GUEST_ABI*)(const void*, const void*, u32, i64);
      u8 lf[92] = {};
      lf[23] = 1;  // DEFAULT_CHARSET = any
      const int eret = p_enumex(dc, lf, (void*)(cb_t)cb, (i64)(uintptr_t)&st, 0);
      CHECK(eret == 1 && st.count >= 1 && st.saw_embedded,
            "EnumFontFamiliesExW calls back with the embedded face");
      // A family that does not exist enumerates nothing.
      enum_state st2{0, false, false};
      const u16 nosuch[] = {'N','o','S','u','c','h','F','a','c','e',0};
      p_enumfam(dc, nosuch, (void*)(cb_t)cb, (i64)(uintptr_t)&st2);
      CHECK(st2.count == 0, "EnumFontFamiliesW(missing) -> zero callbacks");
      // Callback returning 0 stops enumeration and is the return value.
      auto cb_stop = [](const void*, const void*, u32, i64) __attribute__((ms_abi)) -> int { return 0; };
      CHECK(p_enumex(dc, lf, (void*)(cb_t)cb_stop, 0, 0) == 0,
            "EnumFontFamiliesExW stops when callback returns 0");

      // CreateFontW stores face/flags; GetTextFace reports the PHYSICAL
      // fallback face, and the substitution is named in the log.
      const u16 arial[] = {'A','r','i','a','l',0};
      void* font = p_create(-20, 0, 0, 0, 700, 1, 0, 0, 0, 0, 0, 0, 0, arial);
      CHECK(font != nullptr, "CreateFontW(Arial bold italic) creates");
      u8 lf_out[92] = {};
      CHECK(p_getobj(font, 92, lf_out) == 92 && lf_out[20] == 1 &&
                ((const u16*)(lf_out + 28))[0] == 'A',
            "GetObjectW returns stored LOGFONT (face + italic kept)");
      p_sel(dc, font);
      u16 face_out[64] = {};
      const int flen = p_face(dc, 64, face_out);
      char face_narrow[64] = {};
      for (int i = 0; i + 1 < flen && i < 63; ++i)
        face_narrow[i] = (char)face_out[i];
      CHECK(strcmp(face_narrow, "DejaVu Sans Mono") == 0,
            "GetTextFaceW reports physical fallback, not requested Arial");
      CHECK(log_contains("font fallback: 'Arial'"),
            "font fallback is named in the log");
      // Metrics consistency: tmAve == tmMax == CharWidth == extent/char,
      // tmCharSet at the real offset, weight/italic from the LOGFONT.
      u8 tm[60] = {};
      CHECK(p_tm(dc, tm) == 1 && *(i32*)(tm + 0) == 20 &&
                *(i32*)(tm + 20) == 10 && *(i32*)(tm + 24) == 10 &&
                *(i32*)(tm + 28) == 700 && tm[52] == 1 && tm[56] == 0 &&
                *(u16*)(tm + 44) == 0x20 && *(u16*)(tm + 46) == 0xFF,
            "TEXTMETRICW consistent (ave==max, weight, italic, charset)");
      i32 widths[4] = {};
      i32 sz[2] = {};
      const u16 abcd[] = {'A','B','C','D'};
      CHECK(p_cw(dc, 'A', 'D', widths) == 1 && widths[0] == 10 &&
                p_ext(dc, abcd, 4, sz) == 1 && sz[0] == 40 && sz[1] == 20,
            "GetCharWidth sum == GetTextExtentPoint32W == 4*ave");
      CHECK(p_ext(dc, nullptr, 3, sz) == 0 && p_ext(dc, abcd, -1, sz) == 0,
            "GetTextExtentPoint32W rejects NULL/-1");

      // AddFontResource: missing file fails named; a real TTF registers.
      const u16 missing[] = {'n','o','_','s','u','c','h','_','f','o','n','t',
                             '.','t','t','f',0};
      CHECK(p_add(missing) == 0, "AddFontResourceW(missing file) -> 0");
      {
        // Write the same minimal sfnt to a guest-relative file.
        u8 ttf[128] = {};
        auto be16 = [&](int off, u16 v) {
          ttf[off] = (u8)(v >> 8); ttf[off + 1] = (u8)v;
        };
        auto be32 = [&](int off, u32 v) {
          ttf[off] = (u8)(v >> 24); ttf[off + 1] = (u8)(v >> 16);
          ttf[off + 2] = (u8)(v >> 8); ttf[off + 3] = (u8)v;
        };
        be32(0, 0x00010000); be16(4, 1);
        memcpy(ttf + 12, "name", 4);
        be32(20, 28); be32(24, 34);
        be16(28, 0); be16(30, 1); be16(32, 18);
        be16(34, 3); be16(36, 1); be16(38, 0x409);
        be16(40, 1); be16(42, 16); be16(44, 0);
        const char* fam = "TestFace";
        for (int i = 0; i < 8; ++i) be16(46 + i * 2, (u16)fam[i]);
        FILE* f = fopen("tiramisu_test_font.ttf", "wb");
        CHECK(f != nullptr, "write test font file");
        if (f) { fwrite(ttf, 1, sizeof(ttf), f); fclose(f); }
        const u16 path[] = {'t','i','r','a','m','i','s','u','_','t','e','s',
                            't','_','f','o','n','t','.','t','t','f',0};
        CHECK(p_add(path) == 1, "AddFontResourceW(real TTF) -> 1");
        enum_state st3{0, false, false};
        p_enumex(dc, lf, (void*)(cb_t)cb, (i64)(uintptr_t)&st3, 0);
        CHECK(st3.saw_testface,
              "added family appears in EnumFontFamiliesExW");
        CHECK(p_remove(path) == 1 && p_remove(path) == 0,
              "RemoveFontResourceW unregisters once");
        remove("tiramisu_test_font.ttf");
      }
    }
  }

  if (failures) {
    printf("RESULT: %d FAIL\n", failures);
    return 1;
  }
  printf("RESULT: ALL PASS\n");
  return 0;
}
