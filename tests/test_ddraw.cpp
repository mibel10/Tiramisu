// tiramisu/tests/test_ddraw.cpp
// DirectDraw: the guest locks the primary surface, writes a gradient,
// blits, flips — the host backend's present hook fires.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_ddraw.h"
#include "../src/trt/bridge_d3d9.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_ddraw(void);
int trt_bridge_register_gdi(void);
// telemetry_present.h (backend ids: 4 = ddraw)
void trt_telemetry_note_present_backend(int backend, int hr, u32 w, u32 h);
int trt_telemetry_take_present_source(void);
void trt_telemetry_present_breakdown(u64* by_backend, u64* generated,
                                     u32* res_w, u32* res_h);
}

namespace {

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
void linux_log(const char* line) { printf("  [trt] %s\n", line); }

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

// ---- backend observation (the console GPU path) ----
// Full fake host: texture upload + draw + present, with sequence
// numbers so the test can prove upload -> draw -> present order for
// every counted frame, and the presented pixel captured per present.
int g_present_count = 0;
int g_upload_count = 0;
int g_draw_count = 0;
int g_seq = 0;
int g_last_upload_seq = 0;
int g_last_draw_seq = 0;
int g_last_present_seq = 0;
bool g_order_ok = true;
u32* g_tex = nullptr;
u32 g_tex_w = 0, g_tex_h = 0;
u32 g_presented_px0[64];
int g_presented_n = 0;

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_ddraw <guest.exe>\n");
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_ddraw();
  trt_bridge_register_gdi();  // surface GetDC draws through gdi32

  // observe the presentation path the host backend binds on console
  d3d9_hooks hk{};
  hk.width = 1280;
  hk.height = 720;
  hk.create_tex = [](u32 w, u32 h, u32, u32, u32, void*) -> d3d9_handle {
    free(g_tex);
    g_tex = (u32*)calloc((size_t)w * h, 4);
    g_tex_w = w;
    g_tex_h = h;
    return g_tex ? 1 : 0;
  };
  hk.lock = [](d3d9_handle, u32, u32, u32, void*) -> void* { return g_tex; };
  hk.unlock = [](d3d9_handle, void*) {
    ++g_upload_count;
    g_last_upload_seq = ++g_seq;
  };
  hk.release = [](d3d9_handle, void*) {
    free(g_tex);
    g_tex = nullptr;
    g_tex_w = g_tex_h = 0;
  };
  hk.draw_up = [](u32, const void*, u32, u32, const void*, u32, u32, u32,
                  void*) {
    ++g_draw_count;
    g_last_draw_seq = ++g_seq;
  };
  hk.present = [](void*) {
    ++g_present_count;
    const int seq = ++g_seq;
    // a counted present must follow an upload and a draw that both
    // happened after the previous present
    if (!(g_last_present_seq < g_last_upload_seq &&
          g_last_upload_seq < g_last_draw_seq && g_last_draw_seq < seq))
      g_order_ok = false;
    g_last_present_seq = seq;
    if (g_presented_n < 64)
      g_presented_px0[g_presented_n++] = g_tex ? g_tex[0] : 0;
    // act as the real host backend: consume the source tag and report
    // the completed present to telemetry
    const int backend = trt_telemetry_take_present_source();
    trt_telemetry_note_present_backend(backend, 0, g_tex_w, g_tex_h);
  };
  hk.user = nullptr;
  trt_d3d9_set_hooks(&hk);

  printf("tiramisu DirectDraw bridge test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (ddraw bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x3fffffff)\n", (unsigned long long)ret);

  CHECK(ret & 0x001u, "DirectDrawCreateEx -> IDirectDraw7");
  CHECK(ret & 0x002u, "SetCooperativeLevel accepted");
  CHECK(ret & 0x004u, "SetDisplayMode accepted");
  CHECK(ret & 0x008u, "CreateSurface (primary) -> surface");
  CHECK(ret & 0x010u, "Lock handed back pixels + sane pitch");
  CHECK(ret & 0x020u, "pixels written, Unlock accepted");
  CHECK(ret & 0x040u, "GetPixelFormat reports 32bpp RGB");
  CHECK(ret & 0x080u, "offscreen surface created");
  CHECK(ret & 0x100u, "BltFast offscreen -> primary");
  CHECK(ret & 0x200u, "Flip accepted");
  CHECK(ret & 0x400u, "GetCaps reports blit capability");
  CHECK(ret & 0x800u, "GetDisplayMode round-trips");
  CHECK(ret & 0x1000u, "clipper SetHWnd/GetHWnd/SetClipList/GetClipList");
  CHECK(ret & 0x2000u, "QI IID gate + CreateEx IID gate");
  CHECK(ret & 0x4000u, "DDERR codes (palette/colorkey/DC/notfound)");
  CHECK(ret & 0x8000u, "BltFast beyond dst: no crash, no write");
  CHECK(ret & 0x10000u, "flip chain create/attach/Flip x2/override");
  CHECK(ret & 0x20000u, "invalid flip caps named DDERR_INVALIDCAPS");
  CHECK(ret & 0x40000u, "Add/DeleteAttachedSurface real + named");
  CHECK(ret & 0x80000u, "BltFast partial dst + src-rect clip");
  CHECK(ret & 0x100000u, "palette object create/entries/QI/named depths");
  CHECK(ret & 0x200000u, "8bpp palette present + primary palette wins");
  CHECK(ret & 0x400000u, "Blt subrect + stretch + mirror");
  CHECK(ret & 0x800000u, "colorkey stored/override/BltFast keys");
  CHECK(ret & 0x1000000u, "COLORFILL rect + ABI offsets, unsupported named");
  CHECK(ret & 0x2000000u, "format conversion 565/555/24/8pal both ways");
  CHECK(ret & 0x4000000u, "clipper cliplist intersection + truthful caps");
  CHECK(ret & 0x8000000u, "negative/partial clip + overlap no smear");
  CHECK(ret & 0x10000000u, "desc ABI dwSize-keyed 108/116/120/124/136");
  CHECK(ret & 0x20000000u, "enum callbacks + caps/vidmem/device honesty");
  CHECK(ret == 0x3FFFFFFFu, "guest bitmask exact");

  // host-side present truth: every present was preceded by an upload
  // and a draw, and the presented front-buffer pixel sequence is the
  // gradient, then the flip chain's red/green swaps in order.
  static const u32 k_want_px0[] = {
      0xFF000040u,  // Unlock gradient
      0xFF000040u,  // Flip single-buffer primary
      0xFF000040u,  // read-back Unlock after BltFast overflow
      0xFFFF0000u,  // chain front red (Unlock)
      0xFF00FF00u,  // Flip -> back green presented
      0xFF00FF00u,  // read-back Unlock
      0xFFFF0000u,  // Flip -> red again
      0xFFFF0000u,  // read-back Unlock
      0xFF00FF00u,  // Flip(back) override -> green
      0xFF00FF00u,  // read-back Unlock
      0xFF00FF00u,  // BltFast corner, front pixel0 still green
      0xFF0000FFu,  // BltFast src-rect clip wrote blue at (0,0)
      0xFF0000FFu,  // final read-back Unlock
      0xFFFF0000u,  // 8bpp Unlock: index 1 through palette = red
      0xFF0000FFu,  // Flip after SetEntries recolor = blue (SetEntries
                    // itself presented nothing: exact count pins it)
      0xFFFF0000u,  // chain Flip: primary palette red wins over
                    // backbuffer palette green
  };
  const int k_want_n = (int)(sizeof(k_want_px0) / sizeof(k_want_px0[0]));
  CHECK(g_present_count == k_want_n, "backend: exact present count");
  CHECK(g_upload_count == k_want_n && g_draw_count == k_want_n,
        "backend: one upload + one draw per present");
  CHECK(g_order_ok, "backend: upload -> draw -> present order");
  bool px_ok = g_presented_n == k_want_n;
  for (int i = 0; px_ok && i < k_want_n; ++i)
    if (g_presented_px0[i] != k_want_px0[i]) px_ok = false;
  if (!px_ok) {
    printf("  presented px0:");
    for (int i = 0; i < g_presented_n; ++i) printf(" %08x", g_presented_px0[i]);
    printf("\n");
  }
  CHECK(px_ok, "backend: presented front pixels in flip order");
  {
    u64 by[7] = {};
    trt_telemetry_present_breakdown(by, nullptr, nullptr, nullptr);
    CHECK(by[4] == (u64)k_want_n,
          "telemetry: ddraw bucket == real presents");
  }

  // Phase 3 (slice 5): GetDC GDI drawing lands in the surface and
  // presents; gamma ramp applies in the present upload; overlays
  // composite in z-order. Exact present count + front-pixel sequence
  // pins immediate-present-on-show/gamma and composite order.
  {
    const int presents_before = g_present_count;
    const int presented_before = g_presented_n;
    const u64 ret3 = win64_call(img->base + img->entry_rva, 2, 0, 0);
    printf("  guest phase3 returned 0x%llx (want 0x3f)\n",
           (unsigned long long)ret3);
    CHECK(ret3 == 0x3Fu,
          "slice5: GetDC/formats/gamma/overlay/key-alpha/zorder");
    static const u32 k_want3[] = {
        0xFF000000u,  // fill black
        0xFFFF0000u,  // Flip: GetDC SetPixel red presented
        0xFF804020u,  // gamma test color, identity ramp
        0xFF7F4020u,  // SetGammaRamp invert-red: immediate present
        0xFF7F4020u,  // Flip under inverted ramp
        0xFF804020u,  // identity ramp restored: immediate present
        0xFF0000FFu,  // primary blue under overlay
        0xFFFF0000u,  // UpdateOverlay SHOW red: immediate composite
        0xFF0000FFu,  // SetOverlayPosition away: blue again
        0xFF0000FFu,  // Flip, overlay still away
        0xFFFF0000u,  // SetOverlayPosition back to origin
        0xFF00FF00u,  // src-colorkey overlay, green corner survives
        0xFF8080FFu,  // constant-alpha 128 white over blue
        0xFF0000FFu,  // HIDE: blue again
        0xFFFF0000u,  // z-order: overlay A shown
        0xFF00FF00u,  // overlay B shown in front
        0xFFFF0000u,  // A SENDTOFRONT
        0xFF00FF00u,  // B INSERTINFRONTOF A
        0xFF00FF00u,  // A hidden, B still front
        0xFF0000FFu,  // B hidden, blue primary
    };
    const int k_want3_n = (int)(sizeof(k_want3) / sizeof(k_want3[0]));
    CHECK(g_present_count - presents_before == k_want3_n,
          "slice5: exact present count");
    bool px3_ok = g_presented_n - presented_before == k_want3_n;
    for (int i = 0; px3_ok && i < k_want3_n; ++i)
      if (g_presented_px0[presented_before + i] != k_want3[i]) px3_ok = false;
    if (!px3_ok) {
      printf("  phase3 presented px0:");
      for (int i = presented_before; i < g_presented_n; ++i)
        printf(" %08x", g_presented_px0[i]);
      printf("\n");
    }
    CHECK(px3_ok, "slice5: presented pixels (DC/gamma/overlay order)");
  }

  // Phase 2: remove the host backend. Flip/Unlock must fail named
  // (DDERR_NODIRECTDRAWSUPPORT), present nothing, count nothing, and
  // leave the chain unrotated.
  {
    u64 by_before[7] = {};
    trt_telemetry_present_breakdown(by_before, nullptr, nullptr, nullptr);
    const int presents_before = g_present_count;
    d3d9_hooks none{};
    trt_d3d9_set_hooks(&none);
    const u64 ret2 = win64_call(img->base + img->entry_rva, 1, 0, 0);
    printf("  guest phase2 returned 0x%llx (want 0x1f)\n",
           (unsigned long long)ret2);
    CHECK(ret2 == 0x1Fu, "no-host: chain + named Flip/Unlock + no rotate");
    CHECK(g_present_count == presents_before,
          "no-host: zero presents fired");
    u64 by_after[7] = {};
    trt_telemetry_present_breakdown(by_after, nullptr, nullptr, nullptr);
    CHECK(by_after[4] == by_before[4],
          "no-host: zero telemetry presents counted");
  }

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
