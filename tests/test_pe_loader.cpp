// tiramisu/tests/test_pe_loader.cpp
// Offline proof for the trt PE64 loader on a Linux host:
//   1. map the real guest PE (clang-built) at its preferred base (no relocs)
//   2. map it again anywhere (delta != 0 -> DIR64/HIGHLOW relocation pass)
//   3. bind its imports through the module/resolver path
//   4. seal (W^X) and EXECUTE the guest entry under the Win64 ABI
//   5. verify the guest's import call landed in the host and the checksum
//      matches the same arithmetic computed in C
//   6. negative: corrupt DOS header -> TRT_ERR_BAD_DOS, no crash
//   7. negative: managed (.NET) PE64 (COM descriptor set) -> TRT_ERR_MANAGED
//      with the CLR gap named in the log; the boot audit agrees
//   8. negative: 32-bit PE fixture (Celeste.exe's shape, but SizeOfImage=0,
//      so genuinely malformed) -> TRT_ERR_SIZE_OVERFLOW. M7 supersedes the
//      old PE32 rejection: PE32 now routes to trt_map_pe32 and maps
//      (managed PE32 load-only via the mscoree STUB); the fixture fails on
//      its malformed SizeOfImage, not on bitness.
// Console runs the identical loader through the UWP backend.
#include "../src/trt/trt.h"
#include "../src/trt/thunk.h"
#include "../src/trt/delay_load.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

// ---------------- mmap backend ----------------
namespace {

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;
bool g_ignore_preferred = false;  // reloc-path test flips this

void* linux_alloc(size_t bytes, u64 preferred_base) {
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && \
    defined(__clang__) && __has_feature(address_sanitizer))
  {  // ASan's shadow gap swallows the guests' usual preferred bases
     // (0x140000000 is INSIDE it): let the kernel pick; the loader relocates.
    const uintptr_t _b = (uintptr_t)(size_t)preferred_base;
    if (_b >= 0x00008fff7000ull && _b <= 0x02008fff6fffull) preferred_base = 0;
  }
#endif
  if (g_ignore_preferred) preferred_base = 0;
  void* p = mmap(preferred_base ? (void*)(uintptr_t)preferred_base : nullptr,
                 bytes, PROT_READ | PROT_WRITE,
                 preferred_base ? (MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS)
                                : (MAP_PRIVATE | MAP_ANONYMOUS),
                 -1, 0);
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
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(page - 1);
  return mprotect((void*)b, len, p);
}

void linux_release(void* base, size_t bytes) {
  for (int i = 0; i < g_extent_count; ++i) {
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  }
  (void)bytes;
}

void linux_log(const char* line) { printf("  [trt] %s\n", line); }

// capturing log: the negative cases assert the diagnostic text, not just
// the error code (a code without a message is how the mscoree failure hid)
char g_cap_log[8192];
void capture_log(const char* line) {
  const size_t n = strlen(g_cap_log);
  if (n < sizeof(g_cap_log) - 2)
    snprintf(g_cap_log + n, sizeof(g_cap_log) - n, "%s\n", line);
  printf("  [trt] %s\n", line);
}

// ---------------- import plumbing ----------------
// SysV implementations the guest's imports forward into
u32 g_build_value = 0x0042u;
u32 g_log_tag = 0, g_log_value = 0;
bool g_log_called = false;

extern "C" u32 TRT_STDCALL sysv_query_build() { return g_build_value; }
extern "C" void TRT_STDCALL sysv_log_u32(u32 tag, u32 value) {
  g_log_tag = tag;
  g_log_value = value;
  g_log_called = true;
}

// The test fakes carry TRT_STDCALL = ms_abi (Win64) so the guest binds their
// addresses directly — the console-exact path (host and guest share Win64,
// no trampoline needed).

void* test_resolve(void* user, const char* module, const char* symbol,
                   u16 ordinal) {
  (void)user; (void)ordinal;
  if (strcmp(module, "tiramisu_host.dll") == 0) {
    if (strcmp(symbol, "TiramisuHostQueryBuild") == 0) return (void*)&sysv_query_build;
    if (strcmp(symbol, "TiramisuHostLogU32") == 0) return (void*)&sysv_log_u32;
  }
  return nullptr;
}

// call a Win64 function: shadow space + rcx/rdx/r8 args, result in rax
u64 win64_call(void* fn, u64 a, u64 b, u64 c) {
  u64 ret;
  asm volatile(
    "subq $48, %%rsp\n"       // keeps rsp 16-aligned; 40 bytes shadow+pad
    "movq %1, %%rcx\n"
    "movq %2, %%rdx\n"
    "movq %3, %%r8\n"
    "call *%4\n"
    "addq $48, %%rsp\n"
    : "=a"(ret)
    : "r"(a), "r"(b), "r"(c), "r"(fn)
    : "rcx", "rdx", "r8", "r9", "r10", "r11",
      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "memory", "cc");
  return ret;
}


// ---- delay-load test fakes (section 13) ----
static int g_delay_resolve_calls = 0;
static bool g_delay_become_present = false;
extern "C" u64 TRT_STDCALL delay_fake_add(u64 a, u64 b, u64 c, u64 d, u64 e,
                                          u64 f) {
  return a + b + c + d + e + f + 100;
}
extern "C" u64 TRT_STDCALL delay_fake_ordinal(u64, u64, u64, u64, u64, u64) {
  return 0x0D;
}
static void* delay_test_resolve(void*, const char* module, const char* symbol,
                                u16 ordinal) {
  ++g_delay_resolve_calls;
  if (strcmp(module, "present.dll") == 0 ||
      strcmp(module, "present2.dll") == 0) {
    if (symbol && strcmp(symbol, "DelayAdd") == 0)
      return (void*)&delay_fake_add;
    if (!symbol && ordinal == 7) return (void*)&delay_fake_ordinal;
  }
  if (g_delay_become_present && strcmp(module, "missing.dll") == 0 &&
      symbol && strcmp(symbol, "LaterFn") == 0)
    return (void*)&delay_fake_add;
  return nullptr;
}
static int g_notify_seq[16];
static int g_notify_n = 0;
static void* g_notify_override = nullptr;
extern "C" void* TRT_STDCALL delay_notify_hook(u32 notify,
                                               trt_delay_load_info*) {
  if (g_notify_n < 16) g_notify_seq[g_notify_n++] = (int)notify;
  if (notify == TRT_DLI_NOTE_PRE_GET_PROC_ADDRESS) return g_notify_override;
  return nullptr;
}
static int g_fail_kind_seen = -1;
static void* g_fail_return = nullptr;
static char g_fail_dll[64] = {};
static u32 g_fail_err = 0;
extern "C" void* TRT_STDCALL delay_failure_hook(u32 notify,
                                                trt_delay_load_info* info) {
  g_fail_kind_seen = (int)notify;
  if (info) {
    snprintf(g_fail_dll, sizeof(g_fail_dll), "%s",
             info->sz_dll ? info->sz_dll : "");
    g_fail_err = info->dw_last_error;
  }
  return g_fail_return;
}

int failures = 0;
#define CHECK(cond, msg)                                              \
  do {                                                                \
    if (cond) { printf("  PASS %s\n", msg); }                          \
    else { printf("  FAIL %s\n", msg); ++failures; }                   \
  } while (0)

u8* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* buf = (u8*)malloc((size_t)n);
  if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return nullptr; }
  fclose(f);
  *size = (size_t)n;
  return buf;
}

// same arithmetic as the guest, computed host-side; the +5 is the pointer
// table read (3+2) — only correct when the DIR64 relocation pass ran
u32 expected_checksum(u32 build, u64 a, u64 b) {
  u32 x = build ^ 0x1DEAu;
  x += (u32)(a & 0xF) + (u32)(b & 0xF);
  x += 5u;
  // volatile keeps the compiler from folding the loop away; incrementing a
  // volatile is deprecated in C++20, so step it with a plain assignment.
  for (volatile int i = 0; i < 16; i = i + 1) x = x * 16777619u + 1u;
  return x;
}

int run_case(const char* label, const u8* file, size_t size, bool ignore_preferred) {
  printf("case: %s\n", label);
  g_ignore_preferred = ignore_preferred;
  trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &linux_log, nullptr};
  trt_resolver rs = {nullptr, &test_resolve};
  trt_image* img = nullptr;
  int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "map returns OK");
  if (rc != TRT_OK) return failures;
  CHECK(img->base != nullptr, "image base non-null");
  CHECK(img->entry_rva != 0, "entry rva non-zero");

  g_log_called = false; g_log_tag = 0; g_log_value = 0;
  CHECK(trt_seal_image(&be, img) == TRT_OK, "seal OK (W^X flip)");

  const u64 a = 0, b = 0;
  printf("  info exec at %llx (text+%llx)\n",
         (unsigned long long)(uintptr_t)(img->base + img->entry_rva),
         (unsigned long long)img->entry_rva);
  const u64 ret = win64_call(img->base + img->entry_rva, a, b, 0);
  CHECK(g_log_called, "guest import call reached the host");
  CHECK(g_log_tag == 0x1DEAu, "log tag == 0x1DEA");
  CHECK(g_log_value == g_build_value, "log value == build constant");
  CHECK((u32)ret == expected_checksum(g_build_value, a, b),
        "guest checksum matches host-side computation");
  char det[128];
  snprintf(det, sizeof(det), "entry returned 0x%llx", (unsigned long long)ret);
  printf("  info %s (base=%llx)\n", det, (unsigned long long)(uintptr_t)img->base);
  trt_unmap(&be, img);
  return failures;
}

} // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IONBF, 0);  // survive SIGSEGV with logs intact
  if (argc < 4) {
    fprintf(stderr, "usage: %s <guest_hello.exe> <guest_hello_reloc.exe> <guest_hello_fixed.exe>\n", argv[0]);
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) {
    fprintf(stderr, "cannot read %s\n", argv[1]);
    return 2;
  }
  printf("tiramisu offline loader test — guest %s (%zu bytes)\n", argv[1], size);

  size_t size2 = 0;
  u8* file2 = read_file(argv[2], &size2);
  if (!file2) {
    fprintf(stderr, "cannot read %s\n", argv[2]);
    return 2;
  }
  run_case("preferred base (delta == 0, no reloc pass)", file, size, false);
  // reloc guest: linked /BASE:0x1A00000 (internally consistent fixups);
  // backend ignores preferred -> delta != 0 -> DIR64 pass must run
  run_case("relocated base (delta != 0, full reloc pass)", file2, size2, true);

  // fixed-base guest (GameMaker shape, issue #22): /FIXED, no .reloc, no
  // /DYNAMICBASE — it MUST load at its preferred base (0x140000000).
  // Backend honoring preferred -> delta == 0 -> loads and runs.
  size_t size3 = 0;
  u8* file3 = read_file(argv[3], &size3);
  if (!file3) {
    fprintf(stderr, "cannot read %s\n", argv[3]);
    return 2;
  }
  run_case("fixed base at preferred (delta == 0, no reloc pass)", file3, size3, false);

  // negative: same fixed-base guest, backend ignoring preferred -> the
  // loader must refuse it with TRT_ERR_NO_BASE (delta != 0, no relocs),
  // not map it at the wrong base where its absolute addresses would be
  // wrong. This is the vivid/stasis failure mode (issue #22).
  {
    trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &capture_log, nullptr};
    trt_resolver rs = {nullptr, &test_resolve};
    trt_image* img = nullptr;
    g_cap_log[0] = 0;
    g_ignore_preferred = true;
    const int rc = trt_map_pe(&be, &rs, file3, size3, &img);
    g_ignore_preferred = false;
    CHECK(rc == TRT_ERR_NO_BASE, "fixed-base guest + backend ignoring preferred -> TRT_ERR_NO_BASE");
    CHECK(img == nullptr, "no image leaked on NO_BASE error");
    CHECK(strstr(g_cap_log, "NO_BASE") != nullptr,
          "NO_BASE failure names the fixed-base problem in the log");
    CHECK(strstr(trt_errstr(rc), "NO_BASE") != nullptr,
          "trt_errstr names TRT_ERR_NO_BASE");
  }

  {
    trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &capture_log, nullptr};
    const trt_resolver missing{nullptr,
        [](void*, const char*, const char*, u16) -> void* { return nullptr; }};
    trt_image* img = nullptr;
    const trt_image* exports = nullptr;
    g_cap_log[0] = 0;
    CHECK(trt_map_pe64_for_dll_strict(&be, &missing, file, size, &img, &exports) == TRT_ERR_IMPORT &&
              img == nullptr && exports == nullptr && strstr(g_cap_log, "tiramisu_host.dll!"),
          "strict PE64 mapping names a missing import and discards the image");
  }

  // negative: corrupt MZ
  {
    trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &linux_log, nullptr};
    trt_resolver rs = {nullptr, &test_resolve};
    trt_image* img = nullptr;
    file2[0] = 'X';
    const int rc = trt_map_pe(&be, &rs, file2, size2, &img);
    CHECK(rc == TRT_ERR_BAD_DOS, "corrupt MZ -> TRT_ERR_BAD_DOS");
    CHECK(img == nullptr, "no image leaked on error");
  }

  // negative: managed (.NET) PE64 — the guest bytes with only the COM
  // descriptor directory (14) patched in, exactly what a .NET assembly
  // carries. Must fail fast with the dedicated code, not at import bind.
  {
    u8* managed = (u8*)malloc(size);
    memcpy(managed, file, size);
    u32 pe_off = 0;
    memcpy(&pe_off, managed + 0x3c, 4);
    const size_t com_dir = (size_t)pe_off + 24 + 112 + 14 * 8;
    const u32 com_va = 0x1000u, com_sz = 72u;
    memcpy(managed + com_dir, &com_va, 4);
    memcpy(managed + com_dir + 4, &com_sz, 4);
    g_cap_log[0] = 0;
    trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &capture_log, nullptr};
    trt_resolver rs = {nullptr, &test_resolve};
    trt_image* img = nullptr;
    const int rc = trt_map_pe(&be, &rs, managed, size, &img);
    CHECK(rc == TRT_ERR_MANAGED, "managed PE64 (COM descriptor) -> TRT_ERR_MANAGED");
    CHECK(img == nullptr, "no image leaked on managed error");
    CHECK(strstr(g_cap_log, "managed .NET assembly") != nullptr,
          "managed failure names the CLR gap in the log");
    CHECK(strstr(trt_errstr(rc), "MANAGED") != nullptr,
          "trt_errstr names TRT_ERR_MANAGED");
    // the boot audit agrees without mapping anything
    std::vector<std::string> missing;
    CHECK(trt_audit_imports(managed, size, &missing) == TRT_ERR_MANAGED,
          "audit_imports on managed PE64 -> TRT_ERR_MANAGED");
    free(managed);
  }

  // negative: 32-bit PE — Celeste.exe's shape (PE32, COM descriptor, sole
  // import mscoree.dll!_CorExeMain). M7 supersedes the old PE32 rejection
  // by design: PE32 now routes to trt_map_pe32 (managed PE32 maps load-only
  // via the mscoree STUB), so this fixture — SizeOfImage=0, genuinely
  // malformed — fails on its size, not on its bitness.
  {
    u8 pe32[512];
    memset(pe32, 0, sizeof(pe32));
    pe32[0] = 'M'; pe32[1] = 'Z';
    const u32 pe_off = 0x80u;
    memcpy(pe32 + 0x3c, &pe_off, 4);
    memcpy(pe32 + 0x80, "PE\0\0", 4);
    pe32[0x84] = 0x4c; pe32[0x85] = 0x01;  // machine i386
    pe32[0x86] = 1;                          // number of sections
    pe32[0x94] = 224;                        // size of optional header
    pe32[0x98] = 0x0b; pe32[0x99] = 0x01;   // magic PE32
    const u32 n_rva = 16u;
    memcpy(pe32 + 0x98 + 92, &n_rva, 4);
    const u32 com_va = 0x2008u, com_sz = 72u;
    memcpy(pe32 + 0x98 + 96 + 14 * 8, &com_va, 4);
    memcpy(pe32 + 0x98 + 96 + 14 * 8 + 4, &com_sz, 4);
    g_cap_log[0] = 0;
    trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &capture_log, nullptr};
    trt_resolver rs = {nullptr, &test_resolve};
    trt_image* img = nullptr;
    const int rc = trt_map_pe(&be, &rs, pe32, sizeof(pe32), &img);
    CHECK(rc == TRT_ERR_SIZE_OVERFLOW, "PE32 managed -> TRT_ERR_SIZE_OVERFLOW (malformed fixture: SizeOfImage=0)");
    CHECK(img == nullptr, "no image leaked on PE32 error");
    CHECK(strstr(g_cap_log, "SIZE_OVERFLOW") != nullptr,
          "PE32 managed failure names the size problem in the log");
    // same fixture without the COM descriptor: same size failure
    const u32 zero = 0;
    memcpy(pe32 + 0x98 + 96 + 14 * 8, &zero, 4);
    g_cap_log[0] = 0;
    const int rc2 = trt_map_pe(&be, &rs, pe32, sizeof(pe32), &img);
    CHECK(rc2 == TRT_ERR_SIZE_OVERFLOW, "plain PE32 -> TRT_ERR_SIZE_OVERFLOW");
    CHECK(strstr(g_cap_log, "SizeOfImage/alignment insane") != nullptr,
          "plain PE32 failure keeps the size detail");
  }

  // negative: unterminated import DLL name at end-of-image must fail named without OOB read
  {
    std::vector<u8> bad(0x3000, 0);
    bad[0] = 'M'; bad[1] = 'Z';
    const u32 pe_off = 0x80u;
    memcpy(bad.data() + 0x3c, &pe_off, 4);
    memcpy(bad.data() + 0x80, "PE\0\0", 4);
    const u16 mach64 = 0x8664u, nsec = 1, opt_sz = 240u, ch = 0x0022u;
    memcpy(bad.data() + 0x84, &mach64, 2);
    memcpy(bad.data() + 0x86, &nsec, 2);
    memcpy(bad.data() + 0x94, &opt_sz, 2);
    memcpy(bad.data() + 0x96, &ch, 2);
    const u16 magic64 = 0x020bu;
    memcpy(bad.data() + 0x98, &magic64, 2);
    const u32 sec_align = 0x1000u, file_align = 0x200u, sz_img = 0x3000u, sz_hdr = 0x400u;
    const u64 img_base = 0x140000000ULL;
    const u32 entry_rva = 0x1000u, n_rva = 16u;
    const u16 dll_ch = 0x0040u;  // IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE
    memcpy(bad.data() + 0x98 + 16, &entry_rva, 4);
    memcpy(bad.data() + 0x98 + 24, &img_base, 8);
    memcpy(bad.data() + 0x98 + 32, &sec_align, 4);
    memcpy(bad.data() + 0x98 + 36, &file_align, 4);
    memcpy(bad.data() + 0x98 + 56, &sz_img, 4);
    memcpy(bad.data() + 0x98 + 60, &sz_hdr, 4);
    memcpy(bad.data() + 0x98 + 70, &dll_ch, 2);
    memcpy(bad.data() + 0x98 + 108, &n_rva, 4);
    const u32 imp_va = 0x2000u, imp_sz = 40u;
    memcpy(bad.data() + 0x98 + 112 + 8, &imp_va, 4);
    memcpy(bad.data() + 0x98 + 112 + 12, &imp_sz, 4);
    // Single section covering 0x1000..0x3000 from file offset 0x400..0x2400
    const size_t sh_off = 0x98 + 240;
    memcpy(bad.data() + sh_off, ".rdata\0", 8);
    const u32 vsize = 0x2000u, vaddr = 0x1000u, rsize = 0x2000u, roff = 0x400u, sch = 0x40000040u;
    memcpy(bad.data() + sh_off + 8, &vsize, 4);
    memcpy(bad.data() + sh_off + 12, &vaddr, 4);
    memcpy(bad.data() + sh_off + 16, &rsize, 4);
    memcpy(bad.data() + sh_off + 20, &roff, 4);
    memcpy(bad.data() + sh_off + 36, &sch, 4);
    // Import descriptor at RVA 0x2000 (file off 0x1400): Name at 0x2FF8 (non-zero tail), FirstThunk at 0x2030
    const u32 desc_file = 0x400u + 0x1000u;
    const u32 name_rva = 0x2FF8u, ft_rva = 0x2030u;
    memcpy(bad.data() + desc_file + 12, &name_rva, 4);
    memcpy(bad.data() + desc_file + 16, &ft_rva, 4);
    memset(bad.data() + 0x400u + 0x1FF8u, 'A', 8);  // unterminated up to SizeOfImage
    g_cap_log[0] = 0;
    trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &capture_log, nullptr};
    trt_resolver rs = {nullptr, &test_resolve};
    trt_image* img = nullptr;
    const int rc = trt_map_pe(&be, &rs, bad.data(), bad.size(), &img);
    CHECK(rc == TRT_ERR_IMPORT && img == nullptr,
          "unterminated import DLL name at end-of-image fails with TRT_ERR_IMPORT");
    CHECK(strstr(g_cap_log, "not terminated") != nullptr,
          "unterminated import DLL name failure is named in log");
  }

  // regression (Gang Beasts / UnityPlayer): missing UnityPlayer.dll!UnityMain
  // or UnityMain2 must NEVER be synthesized into a silent return-0 stub; it must
  // fail cleanly with TRT_ERR_IMPORT while a resolved UnityPlayer export binds normally.
  {
    auto build_unity_stub_exe = [](const char* mod, const char* sym) {
      std::vector<u8> pe(0x3000, 0);
      pe[0] = 'M'; pe[1] = 'Z';
      const u32 pe_off = 0x80u;
      memcpy(pe.data() + 0x3c, &pe_off, 4);
      memcpy(pe.data() + 0x80, "PE\0\0", 4);
      const u16 mach64 = 0x8664u, nsec = 1, opt_sz = 240u, ch = 0x0022u;
      memcpy(pe.data() + 0x84, &mach64, 2);
      memcpy(pe.data() + 0x86, &nsec, 2);
      memcpy(pe.data() + 0x94, &opt_sz, 2);
      memcpy(pe.data() + 0x96, &ch, 2);
      const u16 magic64 = 0x020bu;
      memcpy(pe.data() + 0x98, &magic64, 2);
      const u32 sec_align = 0x1000u, file_align = 0x200u, sz_img = 0x3000u, sz_hdr = 0x400u;
      const u64 img_base = 0x140000000ULL;
      const u32 entry_rva = 0x1000u, n_rva = 16u;
      const u16 dll_ch = 0x0040u;
      memcpy(pe.data() + 0x98 + 16, &entry_rva, 4);
      memcpy(pe.data() + 0x98 + 24, &img_base, 8);
      memcpy(pe.data() + 0x98 + 32, &sec_align, 4);
      memcpy(pe.data() + 0x98 + 36, &file_align, 4);
      memcpy(pe.data() + 0x98 + 56, &sz_img, 4);
      memcpy(pe.data() + 0x98 + 60, &sz_hdr, 4);
      memcpy(pe.data() + 0x98 + 70, &dll_ch, 2);
      memcpy(pe.data() + 0x98 + 108, &n_rva, 4);
      const u32 imp_va = 0x2000u, imp_sz = 40u;
      memcpy(pe.data() + 0x98 + 112 + 8, &imp_va, 4);
      memcpy(pe.data() + 0x98 + 112 + 12, &imp_sz, 4);
      const size_t sh_off = 0x98 + 240;
      memcpy(pe.data() + sh_off, ".rdata\0", 8);
      const u32 vsize = 0x2000u, vaddr = 0x1000u, rsize = 0x2000u, roff = 0x400u, sch = 0xC0000040u;
      memcpy(pe.data() + sh_off + 8, &vsize, 4);
      memcpy(pe.data() + sh_off + 12, &vaddr, 4);
      memcpy(pe.data() + sh_off + 16, &rsize, 4);
      memcpy(pe.data() + sh_off + 20, &roff, 4);
      memcpy(pe.data() + sh_off + 36, &sch, 4);
      // Section data at file offset 0x400 -> RVA 0x1000; RVA 0x2000 -> file offset 0x1400
      const u32 desc_f = 0x1400u;
      const u32 oft_rva = 0x2040u, iat_rva = 0x2060u, name_rva = 0x2080u, hint_rva = 0x20C0u;
      memcpy(pe.data() + desc_f + 0, &oft_rva, 4);
      memcpy(pe.data() + desc_f + 12, &name_rva, 4);
      memcpy(pe.data() + desc_f + 16, &iat_rva, 4);
      const u64 thunk = hint_rva;
      memcpy(pe.data() + 0x1440u, &thunk, 8);
      memcpy(pe.data() + 0x1460u, &thunk, 8);
      memcpy(pe.data() + 0x1480u, mod, strlen(mod) + 1);
      memcpy(pe.data() + 0x14C2u, sym, strlen(sym) + 1);
      return pe;
    };

    trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &capture_log, nullptr};
    trt_resolver missing_rs = {nullptr, [](void*, const char*, const char*, u16) -> void* { return nullptr; }};

    for (const char* sym : {"UnityMain", "UnityMain2"}) {
      auto pe = build_unity_stub_exe("UnityPlayer.dll", sym);
      trt_image* img = nullptr;
      g_cap_log[0] = 0;
      const int rc = trt_map_pe(&be, &missing_rs, pe.data(), pe.size(), &img);
      char msg[128];
      snprintf(msg, sizeof(msg), "missing UnityPlayer.dll!%s fails with TRT_ERR_IMPORT (not synthesized)", sym);
      CHECK(rc == TRT_ERR_IMPORT && img == nullptr, msg);
      char want[128];
      snprintf(want, sizeof(want), "UnityPlayer.dll!%s", sym);
      CHECK(strstr(g_cap_log, want) != nullptr, "missing UnityPlayer import is named in FAIL log");
    }

    // When UnityPlayer.dll!UnityMain resolves, mapping succeeds and binds the real target.
    static int dummy_unity_main = 0;
    trt_resolver ok_rs = {nullptr, [](void*, const char* m, const char* s, u16) -> void* {
      if (m && s && strcmp(m, "UnityPlayer.dll") == 0 && strcmp(s, "UnityMain") == 0)
        return (void*)&dummy_unity_main;
      return nullptr;
    }};
    auto pe_ok = build_unity_stub_exe("UnityPlayer.dll", "UnityMain");
    trt_image* img_ok = nullptr;
    g_cap_log[0] = 0;
    const int rc_ok = trt_map_pe(&be, &ok_rs, pe_ok.data(), pe_ok.size(), &img_ok);
    CHECK(rc_ok == TRT_OK && img_ok != nullptr, "resolved UnityPlayer.dll!UnityMain maps cleanly");
    if (img_ok) {
      void* bound = nullptr;
      memcpy(&bound, img_ok->base + 0x2060u, 8);
      CHECK(bound == (void*)&dummy_unity_main, "resolved UnityPlayer.dll!UnityMain IAT slot bound");
      trt_unmap(&be, img_ok);
    }
  }


  // ---- W2 Lane E hardening regressions: PE64 bounds, TLS underflow, delay-import zero-RVA,
  //      W^X VirtualSize==0 protection, file-space .bss audit, and thunk W^X/INT3 safety ----
  printf("\n[12] loader + thunk hardening regressions\n");
  {
    auto build_minimal_pe64 = []() -> std::vector<u8> {
      std::vector<u8> pe(0x3000, 0);
      pe[0] = 'M'; pe[1] = 'Z';
      const u32 lfanew = 0x80u;
      memcpy(pe.data() + 0x3C, &lfanew, 4);
      memcpy(pe.data() + 0x80, "PE\0\0", 4);
      const u16 machine = 0x8664u, nsec = 1u, opt_sz = 240u, fchars = 0x0022u;
      memcpy(pe.data() + 0x84, &machine, 2);
      memcpy(pe.data() + 0x86, &nsec, 2);
      memcpy(pe.data() + 0x94, &opt_sz, 2);
      memcpy(pe.data() + 0x96, &fchars, 2);
      const u16 magic = 0x020bu, dll_ch = 0x0040u;
      const u64 img_base = 0x140000000ULL;
      const u32 sec_align = 0x1000u, file_align = 0x200u, sz_img = 0x4000u, sz_hdr = 0x400u, n_rva = 16u;
      memcpy(pe.data() + 0x98, &magic, 2);
      memcpy(pe.data() + 0x98 + 24, &img_base, 8);
      memcpy(pe.data() + 0x98 + 32, &sec_align, 4);
      memcpy(pe.data() + 0x98 + 36, &file_align, 4);
      memcpy(pe.data() + 0x98 + 56, &sz_img, 4);
      memcpy(pe.data() + 0x98 + 60, &sz_hdr, 4);
      memcpy(pe.data() + 0x98 + 70, &dll_ch, 2);
      memcpy(pe.data() + 0x98 + 108, &n_rva, 4);
      const size_t sh_off = 0x98 + 240;
      memcpy(pe.data() + sh_off, ".data\0\0", 8);
      const u32 vsize = 0x2000u, vaddr = 0x1000u, rsize = 0x2000u, roff = 0x400u, sch = 0xC0000040u;
      memcpy(pe.data() + sh_off + 8, &vsize, 4);
      memcpy(pe.data() + sh_off + 12, &vaddr, 4);
      memcpy(pe.data() + sh_off + 16, &rsize, 4);
      memcpy(pe.data() + sh_off + 20, &roff, 4);
      memcpy(pe.data() + sh_off + 36, &sch, 4);
      return pe;
    };

    trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &capture_log, nullptr};
    trt_resolver ok_rs = {nullptr, [](void*, const char*, const char*, u16) -> void* {
      return (void*)(uintptr_t)0x1000;
    }};

    // 12a: short SizeOfOptionalHeader (< 112 and < 112 + 8*num_dirs) -> TRT_ERR_SECTION_BOUNDS
    {
      auto pe = build_minimal_pe64();
      const u16 tiny_opt = 80u;
      memcpy(pe.data() + 0x94, &tiny_opt, 2);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &ok_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_ERR_SECTION_BOUNDS && img == nullptr,
            "PE64 SizeOfOptionalHeader < 112 -> TRT_ERR_SECTION_BOUNDS");
    }
    {
      auto pe = build_minimal_pe64();
      const u16 short_opt = 128u;  // only fits 2 dirs, but num_dirs == 16
      memcpy(pe.data() + 0x94, &short_opt, 2);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &ok_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_ERR_SECTION_BOUNDS && img == nullptr,
            "PE64 SizeOfOptionalHeader too small for NumberOfRvaAndSizes -> TRT_ERR_SECTION_BOUNDS");
    }

    // 12b: PE64 import descriptor with name==0 or first_thunk==0 -> TRT_ERR_IMPORT (never touches DOS header)
    for (int mode = 0; mode < 2; ++mode) {
      auto pe = build_minimal_pe64();
      const u32 imp_va = 0x2000u, imp_sz = 40u;
      memcpy(pe.data() + 0x98 + 112 + 8, &imp_va, 4);
      memcpy(pe.data() + 0x98 + 112 + 12, &imp_sz, 4);
      const u32 name_rva = mode == 0 ? 0u : 0x2080u;
      const u32 iat_rva = mode == 0 ? 0x2060u : 0u;
      memcpy(pe.data() + 0x1400u + 12, &name_rva, 4);
      memcpy(pe.data() + 0x1400u + 16, &iat_rva, 4);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &ok_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_ERR_IMPORT && img == nullptr,
            mode == 0 ? "PE64 import desc name==0 -> TRT_ERR_IMPORT"
                      : "PE64 import desc first_thunk==0 -> TRT_ERR_IMPORT");
    }

    // 12c: PE64 TLS AddressOfCallbacks == base - 4 (used to wrap arr_rva+8 to 4) -> TRT_ERR_TLS_BOUNDS
    {
      // Use a custom alloc that returns a deterministic fixed buffer so we can craft base - 4
      static u8 tls_buf[0x4000];
      trt_backend tls_be = {
          [](size_t bytes, u64) -> void* { return bytes <= sizeof(tls_buf) ? (void*)tls_buf : nullptr; },
          [](void*, size_t, unsigned) -> int { return 0; },
          [](void*, size_t) {},
          &capture_log,
          nullptr};
      auto pe = build_minimal_pe64();
      const u32 tls_va = 0x1800u, tls_sz = 40u;
      memcpy(pe.data() + 0x98 + 112 + 9 * 8, &tls_va, 4);
      memcpy(pe.data() + 0x98 + 112 + 9 * 8 + 4, &tls_sz, 4);
      // Section .data maps file 0x400 -> RVA 0x1000, so RVA 0x1800 is file 0xC00.
      // trt_tls_directory64::address_of_callbacks is at offset +24.
      const u64 below_base = (u64)(uintptr_t)tls_buf - 4ULL;
      memcpy(pe.data() + 0xC00u + 24, &below_base, 8);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&tls_be, &ok_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_ERR_TLS_BOUNDS && img == nullptr,
            "PE64 TLS AddressOfCallbacks below base (base-4 wrap) -> TRT_ERR_TLS_BOUNDS");
    }

    // 12d: PE64 delay-import descriptor with int_rva==0 or iat_rva==0 skipped cleanly, DOS header intact
    {
      auto pe = build_minimal_pe64();
      const u32 dd_va = 0x2000u, dd_sz = 64u;
      memcpy(pe.data() + 0x98 + 112 + 13 * 8, &dd_va, 4);
      memcpy(pe.data() + 0x98 + 112 + 13 * 8 + 4, &dd_sz, 4);
      // attributes=1 (RVA-based), name_rva=0x2080, iat_rva=0 (invalid!), int_rva=0x2040
      const u32 attrs = 1u, name_rva = 0x2080u, iat_rva = 0u, int_rva = 0x2040u;
      memcpy(pe.data() + 0x1400u + 0, &attrs, 4);
      memcpy(pe.data() + 0x1400u + 4, &name_rva, 4);
      memcpy(pe.data() + 0x1400u + 12, &iat_rva, 4);
      memcpy(pe.data() + 0x1400u + 16, &int_rva, 4);
      memcpy(pe.data() + 0x1480u, "fake.dll", 9);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &ok_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_OK && img != nullptr && img->base[0] == 'M' && img->base[1] == 'Z',
            "PE64 delay descriptor with iat_rva==0 skipped without clobbering DOS header");
      if (img) trt_unmap(&be, img);
    }

    // 12e: trt_protect_image on section with VirtualSize==0 and SizeOfRawData==0x2000 protects full 0x2000
    {
      static size_t s_last_prot_len = 0;
      trt_backend prot_be = {
          &linux_alloc,
          [](void*, size_t bytes, unsigned) -> int { s_last_prot_len = bytes; return 0; },
          &linux_release,
          &capture_log,
          nullptr};
      auto pe = build_minimal_pe64();
      const size_t sh_off = 0x98 + 240;
      const u32 zero_vsize = 0u;
      memcpy(pe.data() + sh_off + 8, &zero_vsize, 4);  // VirtualSize=0, SizeOfRawData=0x2000
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&prot_be, &ok_rs, pe.data(), pe.size(), &img);
      s_last_prot_len = 0;
      const int prc = img ? trt_protect_image(&prot_be, img) : -1;
      CHECK(rc == TRT_OK && prc == TRT_OK && s_last_prot_len == 0x2000u,
            "trt_protect_image protects full SizeOfRawData (0x2000) when VirtualSize==0");
      if (img) trt_unmap(&prot_be, img);
    }

    // 12f: fv_rva2off rejects .bss (SizeOfRawData==0) in trt_audit_imports
    {
      auto pe = build_minimal_pe64();
      const size_t sh_off = 0x98 + 240;
      const u32 zero_raw = 0u;
      memcpy(pe.data() + sh_off + 16, &zero_raw, 4);  // SizeOfRawData = 0 (.bss)
      memcpy(pe.data() + sh_off + 20, &zero_raw, 4);  // PointerToRawData = 0
      const u32 imp_va = 0x1000u, imp_sz = 40u;
      memcpy(pe.data() + 0x98 + 112 + 8, &imp_va, 4);
      memcpy(pe.data() + 0x98 + 112 + 12, &imp_sz, 4);
      std::vector<std::string> missing;
      const int arc = trt_audit_imports(pe.data(), pe.size(), &missing);
      CHECK(arc == TRT_OK && missing.empty(),
            "trt_audit_imports ignores unbacked .bss section instead of reading DOS header");
    }

    // 12g: thunk hardening — protect failure releases page & returns nullptr; INT3 padding; null log safe
    {
      trt_core_log(nullptr);  // must not crash
      static int s_fail_released = 0;
      s_fail_released = 0;
      trt_backend fail_prot_be = {
          [](size_t bytes, u64) -> void* { return malloc(bytes); },
          [](void*, size_t, unsigned) -> int { return -1; },  // simulate W^X protect failure
          [](void* p, size_t) { ++s_fail_released; free(p); },
          &capture_log,
          nullptr};
      // First thunk page in this process: protect failure must release page and return nullptr.
      void* failed_tk = trt_thunk_make_ext(&fail_prot_be, "TEST_FAIL", "failmod.dll", "FailSym", 0);
      CHECK(failed_tk == nullptr && s_fail_released == 1,
            "trt_thunk_make_ext releases page and returns nullptr on W^X protect failure");
      // Next call with a working backend allocates a clean RX page with INT3 padding.
      void* tk = trt_thunk_make_ext(&be, "TEST_W2", "w2mod.dll", "W2HardenedSym", 0x42);
      CHECK(tk != nullptr, "trt_thunk_make_ext returns callable stub");
      if (tk) {
        const unsigned char* bytes = (const unsigned char*)tk;
        CHECK(bytes[63] == 0xCC, "thunk stub trailing padding filled with INT3 (0xCC)");
        char mod_out[64] = {};
        CHECK(trt_thunk_copy_module_for_pc(tk, mod_out, sizeof(mod_out)) == 1 &&
                  strcmp(mod_out, "w2mod.dll") == 0,
              "trt_thunk_copy_module_for_pc resolves owning module");
      }
    }
  }


  // ---- 13. delay-load laziness: arm at load, bind at first call ----
  printf("\n[13] delay-load lazy binding + helper/hooks/unload\n");
  {
    trt_backend be = {&linux_alloc, &linux_protect, &linux_release,
                      &capture_log, nullptr};
    trt_modules_register_defaults();
    static const trt_named_fn present_fns[] = {
        {"DelayAdd", (void*)&delay_fake_add}};
    trt_module_register("present.dll", TRT_ROUTE_BUILTIN, present_fns, 1);
    trt_delayload_set_raise_for_test(0);  // assert failure path, no SEH death
    trt_pfn_dli_notify_hook2 = (void*)&delay_notify_hook;
    trt_pfn_dli_failure_hook2 = (void*)&delay_failure_hook;

    auto build_delay_pe = [](const char* module, const char* symbol,
                             u16 ordinal) -> std::vector<u8> {
      std::vector<u8> pe(0x3000, 0);
      pe[0] = 'M'; pe[1] = 'Z';
      const u32 lfanew = 0x80u;
      memcpy(pe.data() + 0x3C, &lfanew, 4);
      memcpy(pe.data() + 0x80, "PE\0\0", 4);
      const u16 machine = 0x8664u, nsec = 1u, opt_sz = 240u, fchars = 0x0022u;
      memcpy(pe.data() + 0x84, &machine, 2);
      memcpy(pe.data() + 0x86, &nsec, 2);
      memcpy(pe.data() + 0x94, &opt_sz, 2);
      memcpy(pe.data() + 0x96, &fchars, 2);
      const u16 magic = 0x020bu, dll_ch = 0x0040u;
      const u64 img_base = 0x140000000ULL;
      const u32 sec_align = 0x1000u, file_align = 0x200u, sz_img = 0x4000u,
                sz_hdr = 0x400u, n_rva = 16u;
      memcpy(pe.data() + 0x98, &magic, 2);
      memcpy(pe.data() + 0x98 + 24, &img_base, 8);
      memcpy(pe.data() + 0x98 + 32, &sec_align, 4);
      memcpy(pe.data() + 0x98 + 36, &file_align, 4);
      memcpy(pe.data() + 0x98 + 56, &sz_img, 4);
      memcpy(pe.data() + 0x98 + 60, &sz_hdr, 4);
      memcpy(pe.data() + 0x98 + 70, &dll_ch, 2);
      memcpy(pe.data() + 0x98 + 108, &n_rva, 4);
      const size_t sh_off = 0x98 + 240;
      memcpy(pe.data() + sh_off, ".data\0\0", 8);
      const u32 vsize = 0x2000u, vaddr = 0x1000u, rsize = 0x2000u,
                roff = 0x400u, sch = 0xC0000040u;
      memcpy(pe.data() + sh_off + 8, &vsize, 4);
      memcpy(pe.data() + sh_off + 12, &vaddr, 4);
      memcpy(pe.data() + sh_off + 16, &rsize, 4);
      memcpy(pe.data() + sh_off + 20, &roff, 4);
      memcpy(pe.data() + sh_off + 36, &sch, 4);
      auto off = [](u32 rva) { return (size_t)(rva - 0x1000u + 0x400u); };
      // delay directory at RVA 0x2000, 64 bytes (descriptor + terminator)
      const u32 dd_va = 0x2000u, dd_sz = 64u;
      memcpy(pe.data() + 0x98 + 112 + 13 * 8, &dd_va, 4);
      memcpy(pe.data() + 0x98 + 112 + 13 * 8 + 4, &dd_sz, 4);
      const u32 desc[8] = {1u, 0x20A0u, 0x2080u, 0x2060u,
                           0x2040u, 0u, 0u, 0u};
      memcpy(pe.data() + off(0x2000u), desc, sizeof(desc));
      const u64 thunk = ordinal ? (0x8000000000000000ULL | ordinal) : 0x20E0u;
      memcpy(pe.data() + off(0x2040u), &thunk, 8);       // INT
      const u64 guest_thunk = 0x1111111111111111ULL;
      memcpy(pe.data() + off(0x2060u), &guest_thunk, 8);  // IAT initial
      const u64 dead = 0xDEADULL;
      memcpy(pe.data() + off(0x2080u), &dead, 8);         // module slot
      memcpy(pe.data() + off(0x20A0u), module, strlen(module) + 1);
      if (symbol) memcpy(pe.data() + off(0x20E0u) + 2, symbol,
                         strlen(symbol) + 1);
      return pe;
    };
    typedef u64 (TRT_STDCALL* delay_add_fn)(u64, u64, u64, u64, u64, u64);
    auto iat_fn = [](trt_image* img) -> void* {
      void* fn = nullptr;
      memcpy(&fn, img->base + 0x2060u, 8);
      return fn;
    };
    auto mod_handle = [](trt_image* img) -> void* {
      void* h = nullptr;
      memcpy(&h, img->base + 0x2080u, 8);
      return h;
    };
    trt_resolver delay_rs = {nullptr, &delay_test_resolve};

    // 13a: lazy arm -> first call binds (args incl. stack args intact),
    // notify sequence, second call direct, unload resets + reloads.
    {
      g_delay_resolve_calls = 0;
      g_notify_n = 0;
      auto pe = build_delay_pe("present.dll", "DelayAdd", 0);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &delay_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_OK && img != nullptr, "delay PE maps");
      CHECK(g_delay_resolve_calls == 0,
            "resolver NOT called at load for delay import");
      CHECK(img && mod_handle(img) == nullptr,
            "module-handle slot NULL at load (no fake handle)");
      CHECK(img && iat_fn(img) != (void*)&delay_fake_add &&
                iat_fn(img) != (void*)(uintptr_t)0x1111111111111111ULL,
            "IAT slot armed with lazy trampoline at load");
      u64 result = img ? ((delay_add_fn)iat_fn(img))(1, 2, 3, 4, 5, 6) : 0;
      CHECK(result == 121, "first delay call returns real fn result (stack args intact)");
      CHECK(g_delay_resolve_calls == 1, "resolver called once at first call");
      CHECK(img && iat_fn(img) == (void*)&delay_fake_add,
            "IAT slot patched to real fn after first call");
      CHECK(img && mod_handle(img) != nullptr &&
                mod_handle(img) != (void*)(uintptr_t)0x1000,
            "module-handle slot set to real/synthetic handle after bind");
      CHECK(g_notify_n == 4 && g_notify_seq[0] == TRT_DLI_START_PROCESSING &&
                g_notify_seq[1] == TRT_DLI_NOTE_PRE_LOAD_LIBRARY &&
                g_notify_seq[2] == TRT_DLI_NOTE_PRE_GET_PROC_ADDRESS &&
                g_notify_seq[3] == TRT_DLI_NOTE_END_PROCESSING,
            "notify hook sequence Start/PreLoad/PreGetProc/End");
      result = img ? ((delay_add_fn)iat_fn(img))(10, 0, 0, 0, 0, 0) : 0;
      CHECK(result == 110 && g_delay_resolve_calls == 1,
            "second delay call direct, no re-resolve");
      CHECK(trt_f_unload_delay_loaded_dll2("present.dll") == 1,
            "unload of synthetic delay module returns TRUE");
      CHECK(img && iat_fn(img) != (void*)&delay_fake_add &&
                mod_handle(img) == nullptr,
            "unload resets IAT slot and clears module handle");
      result = img ? ((delay_add_fn)iat_fn(img))(1, 1, 1, 1, 1, 1) : 0;
      CHECK(result == 106 && g_delay_resolve_calls == 2,
            "call after unload re-resolves and works");
      CHECK(trt_f_unload_delay_loaded_dll2("never-loaded.dll") == 0,
            "unload of never delay-loaded module returns FALSE");
      if (img) trt_unmap(&be, img);
    }

    // 13b: missing DLL: load succeeds, call fails named via failure hook,
    // slot retryable once the DLL becomes present.
    {
      g_delay_resolve_calls = 0;
      g_delay_become_present = false;
      g_fail_kind_seen = -1;
      g_fail_return = nullptr;
      auto pe = build_delay_pe("missing.dll", "LaterFn", 0);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &delay_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_OK && img != nullptr,
            "missing delay DLL does not fail the load");
      CHECK(g_delay_resolve_calls == 0, "missing delay DLL not probed at load");
      const u64 result =
          img ? ((delay_add_fn)iat_fn(img))(1, 2, 3, 4, 5, 6) : 999;
      CHECK(result == 0, "missing delay DLL call honest-fails (raise off in test)");
      CHECK(g_fail_kind_seen == TRT_DLI_FAIL_LOAD_LIB &&
                strcmp(g_fail_dll, "missing.dll") == 0 && g_fail_err == 126,
            "failure hook dliFailLoadLib with DelayLoadInfo filled");
      CHECK(img && iat_fn(img) != (void*)&delay_fake_add,
            "failed delay slot stays armed (retryable, not stub-patched)");
      g_delay_become_present = true;
      trt_module_register("missing.dll", TRT_ROUTE_BUILTIN, present_fns, 1);
      const u64 retry =
          img ? ((delay_add_fn)iat_fn(img))(1, 2, 3, 4, 5, 6) : 0;
      CHECK(retry == 121, "delay slot retries and binds once DLL present");
      if (img) trt_unmap(&be, img);
    }

    // 13c: missing proc in present DLL: dliFailGetProc, hook-supplied
    // proc is used and patched.
    {
      g_fail_kind_seen = -1;
      g_fail_return = (void*)&delay_fake_add;
      auto pe = build_delay_pe("present.dll", "NoSuchFn", 0);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &delay_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_OK && img != nullptr, "missing-proc delay PE maps");
      const u64 result =
          img ? ((delay_add_fn)iat_fn(img))(1, 2, 3, 4, 5, 6) : 0;
      CHECK(g_fail_kind_seen == TRT_DLI_FAIL_GET_PROC && g_fail_err == 127,
            "failure hook dliFailGetProc with ERROR_PROC_NOT_FOUND");
      CHECK(result == 121 && img && iat_fn(img) == (void*)&delay_fake_add,
            "failure-hook proc used and patched into IAT slot");
      g_fail_return = nullptr;
      if (img) trt_unmap(&be, img);
    }

    // 13d: __delayLoadHelper2 direct, by ordinal, idempotent.
    {
      g_delay_resolve_calls = 0;
      auto pe = build_delay_pe("present.dll", nullptr, 7);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &delay_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_OK && img != nullptr, "ordinal delay PE maps");
      void* fn = img ? trt_delay_load_helper2(img->base + 0x2000u,
                                              (void**)(img->base + 0x2060u))
                     : nullptr;
      CHECK(fn == (void*)&delay_fake_ordinal &&
                img && iat_fn(img) == (void*)&delay_fake_ordinal,
            "__delayLoadHelper2 binds by ordinal and patches slot");
      const int calls = g_delay_resolve_calls;
      void* fn2 = img ? trt_delay_load_helper2(img->base + 0x2000u,
                                               (void**)(img->base + 0x2060u))
                      : nullptr;
      CHECK(fn2 == fn && g_delay_resolve_calls == calls,
            "__delayLoadHelper2 idempotent when already bound");
      if (img) trt_unmap(&be, img);
    }

    // 13e: PreGetProcAddress notify override wins; HrLoadAllImportsForDll.
    {
      trt_f_unload_delay_loaded_dll2("present.dll");
      g_notify_override = (void*)&delay_fake_ordinal;
      auto pe = build_delay_pe("present.dll", "DelayAdd", 0);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &delay_rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_OK && img != nullptr, "override delay PE maps");
      const u64 result =
          img ? ((delay_add_fn)iat_fn(img))(1, 2, 3, 4, 5, 6) : 0;
      CHECK(result == 0x0D, "dliNotePreGetProcAddress override honored");
      g_notify_override = nullptr;
      if (img) trt_unmap(&be, img);

      trt_module_register("present2.dll", TRT_ROUTE_BUILTIN, present_fns, 1);
      auto pe2 = build_delay_pe("present2.dll", "DelayAdd", 0);
      trt_image* img2 = nullptr;
      const int rc2 = trt_map_pe(&be, &delay_rs, pe2.data(), pe2.size(), &img2);
      CHECK(rc2 == TRT_OK && img2 != nullptr, "HrLoadAll delay PE maps");
      CHECK(trt_hr_load_all_imports_for_dll("present2.dll") == 0 &&
                img2 && iat_fn(img2) == (void*)&delay_fake_add,
            "__HrLoadAllImportsForDll binds all slots, S_OK");
      CHECK(trt_hr_load_all_imports_for_dll("no-such-delay.dll") ==
                (int)0x8007007Eu,
            "__HrLoadAllImportsForDll unknown module honest HRESULT");
      if (img2) trt_unmap(&be, img2);
    }

    trt_pfn_dli_notify_hook2 = nullptr;
    trt_pfn_dli_failure_hook2 = nullptr;
    trt_delayload_set_raise_for_test(1);
  }

  free(file3);
  free(file2);
  free(file);
  printf(failures ? "\nRESULT: %d FAILURES\n" : "\nRESULT: ALL PASS\n",
         failures);
  return failures ? 1 : 0;
}
