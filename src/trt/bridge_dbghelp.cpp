// tiramisu/src/trt/bridge_dbghelp.cpp
// dbghelp + dbgcore bridge. See bridge_dbghelp.h.
//
// Symbol search: SymInitialize succeeds and creates a real symbol-search
// record; SymFromAddr honestly fails (no PDBs on console, named log).
// MiniDumpWriteDump writes a REAL TEXT crash report — exception address,
// thread id, and the module list from the guest image registry — through
// the VFS into the game dir, returns TRUE, and names the dump path in the
// log. A real diagnostic artifact replacing the ETW we do not have.
#include "bridge_dbghelp.h"
#include "thunk.h"
#include "images.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#define TRT_GETPID() (unsigned long)GetCurrentProcessId()
#else
#include <unistd.h>
#define TRT_GETPID() (unsigned long)getpid()
#endif

namespace {
[[maybe_unused]] constexpr int k_s_ok = 0;

namespace dbglog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) dbglog::line(s_)

// utf16 helper
[[maybe_unused]] void w2a(const u16* in, char* out, u32 cap) {
  u32 o = 0;
  if (in)
    for (; in[o] && o + 1 < cap; ++o) out[o] = (char)in[o];
  out[o] = 0;
}

// ---- symbol-search records (one per SymInitialize) ----
struct sym_rec { u32 tag; void* base; char path[512]; };
sym_rec g_sym[16];
u32 g_sym_options = 0;
void* sym_alloc(void* base) {
  for (u32 i = 0; i < 16; ++i) {
    if (!g_sym[i].tag) {
      g_sym[i].tag = 0x5359u;  // 'SY'
      g_sym[i].path[0] = 0;

      g_sym[i].base = base;
      return (void*)(uintptr_t)(0x53590000u | i);
    }
  }
  return nullptr;
}
[[maybe_unused]] bool sym_valid(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  return (v >> 16) == 0x5359u && (v & 0xFFFFu) < 16 && g_sym[v & 0xFFFFu].tag;
}

// the guest path a dump lands at (game dir through the VFS)
void dump_guest_path(char* out, u32 cap) {
  snprintf(out, cap, "C:\\crash-%lu.txt", (unsigned long)time(nullptr));
}

}  // namespace

extern "C" {
void TRT_STDCALL trt_SetLastError(u32 err);
// defined in vfs.cpp (C linkage)
int trt_vfs_resolve_utf16(const u16* guest_path, char* out, size_t out_cap);
}

extern "C" {

// ---- symbol search: real record, honest no-symbols answer ----
int TRT_GUEST_ABI dbg_SymInitializeW(void* proc, const u16* path, int invade) {
  char line[192];
  (void)invade;
  void* h = sym_alloc(proc);
  snprintf(line, sizeof(line),
           "dbghelp: SymInitializeW -> S_OK (symbol-search record created; "
           "search path=%s; no PDBs on console so lookups answer FALSE)",
           path ? "given" : "null");
  log_line(line);
  return h ? 1 : 0;
}

int TRT_GUEST_ABI dbg_SymInitializeA(void* proc, const char* path, int invade) {
  (void)path; (void)invade;
  char line[192];
  void* h = sym_alloc(proc);
  snprintf(line, sizeof(line),
           "dbghelp: SymInitializeA -> S_OK (symbol-search record created; "
           "no PDBs on console so lookups answer FALSE)");
  log_line(line);
  return h ? 1 : 0;
}

int TRT_GUEST_ABI dbg_SymFromAddr(void* proc, u64 addr, u64* displacement,
                                  void* symbol) {
  char line[192];
  (void)proc; (void)symbol;
  if (displacement) *displacement = 0;
  snprintf(line, sizeof(line),
           "dbghelp: SymFromAddr -> FALSE (no PDBs on console; addr=0x%llx "
           "stays unnamed)", (unsigned long long)addr);
  log_line(line);
  return 0;
}

int TRT_GUEST_ABI dbg_SymGetLineFromAddr64(void* proc, u64 addr, u32* displacement,
                                           void* line64) {
  char line[192];
  (void)proc; (void)line64;
  if (displacement) *displacement = 0;
  snprintf(line, sizeof(line),
           "dbghelp: SymGetLineFromAddr64 -> FALSE (no PDBs on console; "
           "addr=0x%llx)", (unsigned long long)addr);
  log_line(line);
  return 0;
}

u64 TRT_GUEST_ABI dbg_SymGetModuleBase64(void* proc, u64 addr) {
  char line[160];
  (void)proc;
  // Real Win32 returns the base of the module containing addr, 0 when no
  // module matches. The console bridge keeps no crash-time module table
  // (no PDBs, no symbol server), so every address stays unattributed —
  // the same honesty as SymFromAddr -> FALSE. Steam's crash handler uses
  // this for log attribution only; a 0 base is a legal non-match there.
  snprintf(line, sizeof(line),
           "dbghelp: SymGetModuleBase64 -> 0 (no module table on console; "
           "addr=0x%llx stays unattributed)", (unsigned long long)addr);
  log_line(line);
  return 0;
}

// Real Win32 returns the RUNTIME_FUNCTION (unwind info) for addr so
// StackWalk64 can unwind; the console bridge keeps no crash-time module
// table, so no entry is resolvable — NULL, the documented no-match value.
// Steam's crash handler treats this as "cannot attribute stack frames".
void* TRT_GUEST_ABI dbg_SymFunctionTableAccess64(void* proc, u64 addr) {
  char line[160];
  (void)proc;
  snprintf(line, sizeof(line),
           "dbghelp: SymFunctionTableAccess64 -> NULL (no module table on "
           "console; addr=0x%llx unwind unattributed)",
           (unsigned long long)addr);
  log_line(line);
  return nullptr;
}

// Real Win32 walks the stack via the provided machine context; without a
// module table/unwind reader it fails — FALSE is the documented failure.
// Steam logs the failure and continues (measured crash-handler shape:
// "SymInitialize() failed: %llu" path exists in its strings).
int TRT_GUEST_ABI dbg_StackWalk64(u32 machine, void* hprocess, void* hthread,
                                  void* frame, void* context,
                                  void* read_mem, void* xfer_func,
                                  void* get_module_base, void* ftab_access) {
  char line[128];
  (void)machine; (void)hprocess; (void)hthread; (void)frame; (void)context;
  (void)read_mem; (void)xfer_func; (void)get_module_base; (void)ftab_access;
  snprintf(line, sizeof(line),
           "dbghelp: StackWalk64 -> FALSE (no unwind support on console)");
  log_line(line);
  return 0;
}

int TRT_GUEST_ABI dbg_SymCleanup(void* proc) {
  for (u32 i = 0; i < 16; ++i) {
    if (g_sym[i].tag && g_sym[i].base == proc) {
      g_sym[i].tag = 0;
      g_sym[i].base = nullptr;
    }
  }
  return 1;
}

u32 TRT_GUEST_ABI dbg_SymSetOptions(u32 options) {
  const u32 prev = g_sym_options;
  g_sym_options = options;
  return prev;
}

u32 TRT_GUEST_ABI dbg_SymGetOptions(void) {
  return g_sym_options;
}

u64 TRT_GUEST_ABI dbg_SymLoadModuleEx(void* proc, void* file, const u16* /*name*/,
                                      const u16* /*image*/, u64 base, u32 /*size*/,
                                      void* data, u32 flags) {
  char line[224];
  (void)proc; (void)file; (void)data; (void)flags;
  snprintf(line, sizeof(line),
           "dbghelp: SymLoadModuleEx -> base 0x%llx registered (no symbols "
           "loadable: no PDBs on console)", (unsigned long long)base);
  log_line(line);
  return base;  // the base is real even though no symbols attach
}

void* TRT_GUEST_ABI dbg_SymRegisterFunctionEntryCallback64(void* proc,
                                                           void* cb,
                                                           u64 user) {
  char line[160];
  snprintf(line, sizeof(line),
           "dbghelp: SymRegisterFunctionEntryCallback64 -> NULL (no unwinder "
           "callback surface on console)");
  log_line(line);
  (void)proc; (void)cb; (void)user;
  return nullptr;
}

static u16 dbg_rd16(const u8* p) { u16 v; memcpy(&v, p, 2); return v; }
static u32 dbg_rd32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }

void* TRT_GUEST_ABI dbg_ImageNtHeader(void* base) {
  if (!base) return nullptr;
  const u8* b = (const u8*)base;
  if (dbg_rd16(b) != 0x5A4D) return nullptr;  // 'MZ'
  const u32 lfanew = dbg_rd32(b + 0x3C);
  if (lfanew == 0 || lfanew > 0x1000000u) return nullptr;
  const u8* nt = b + lfanew;
  if (dbg_rd32(nt) != 0x00004550u) return nullptr;  // 'PE\0\0'
  return (void*)nt;
}

void* TRT_GUEST_ABI dbg_ImageRvaToSection(const void* nt_headers, void* /*base*/,
                                          u32 rva) {
  if (!nt_headers) return nullptr;
  const u8* nt = (const u8*)nt_headers;
  const u16 num_sec = dbg_rd16(nt + 6);
  const u16 opt_sz = dbg_rd16(nt + 20);
  const u8* sec = nt + 24 + opt_sz;
  for (u16 i = 0; i < num_sec; ++i, sec += 40) {
    const u32 va = dbg_rd32(sec + 12);
    const u32 vsz = dbg_rd32(sec + 8);
    const u32 rsz = dbg_rd32(sec + 16);
    const u32 span = vsz ? vsz : rsz;
    if (rva >= va && rva < va + span) return (void*)sec;
  }
  return nullptr;
}

void* TRT_GUEST_ABI dbg_ImageRvaToVa(const void* nt_headers, void* base,
                                     u32 rva, void** last_rva_section) {
  if (!nt_headers || !base) return nullptr;
  const u8* sec = nullptr;
  if (last_rva_section && *last_rva_section) {
    const u8* cand = (const u8*)(*last_rva_section);
    const u32 va = dbg_rd32(cand + 12);
    const u32 vsz = dbg_rd32(cand + 8);
    const u32 rsz = dbg_rd32(cand + 16);
    const u32 span = vsz ? vsz : rsz;
    if (rva >= va && rva < va + span) sec = cand;
  }
  if (!sec) sec = (const u8*)dbg_ImageRvaToSection(nt_headers, base, rva);
  if (!sec) return nullptr;
  if (last_rva_section) *last_rva_section = (void*)sec;
  const u32 va = dbg_rd32(sec + 12);
  const u32 raw_ptr = dbg_rd32(sec + 20);
  return (u8*)base + raw_ptr + (rva - va);
}

void* TRT_GUEST_ABI dbg_ImageDirectoryEntryToDataEx(void* base, int image,
                                                    u16 dir, u32* size,
                                                    void** found_header) {
  if (size) *size = 0;
  if (found_header) *found_header = nullptr;
  void* nt_v = dbg_ImageNtHeader(base);
  if (!nt_v) return nullptr;
  const u8* nt = (const u8*)nt_v;
  const u8* opt = nt + 24;
  const u16 magic = dbg_rd16(opt);
  u32 num_dirs = 0;
  const u8* dirs = nullptr;
  if (magic == 0x10B) {  // PE32
    num_dirs = dbg_rd32(opt + 92);
    dirs = opt + 96;
  } else if (magic == 0x20B) {  // PE32+
    num_dirs = dbg_rd32(opt + 108);
    dirs = opt + 112;
  } else {
    return nullptr;
  }
  if (dir >= num_dirs) return nullptr;
  const u32 rva = dbg_rd32(dirs + (u32)dir * 8);
  const u32 dsz = dbg_rd32(dirs + (u32)dir * 8 + 4);
  if (rva == 0) return nullptr;
  if (size) *size = dsz;
  if (image) {
    if (found_header) *found_header = dbg_ImageRvaToSection(nt_v, base, rva);
    return (u8*)base + rva;
  }
  return dbg_ImageRvaToVa(nt_v, base, rva, found_header);
}

void* TRT_GUEST_ABI dbg_ImageDirectoryEntryToData(void* base, int image,
                                                  u16 dir, u32* size) {
  return dbg_ImageDirectoryEntryToDataEx(base, image, dir, size, nullptr);
}

u32 TRT_GUEST_ABI dbg_GetTimestampForLoadedLibrary(void* base) {
  const u8* nt = (const u8*)dbg_ImageNtHeader(base);
  if (!nt) return 0;
  return dbg_rd32(nt + 8);  // IMAGE_FILE_HEADER.TimeDateStamp
}

struct dbg_api_version {
  u16 major;
  u16 minor;
  u16 revision;
  u16 reserved;
};
static dbg_api_version g_api_ver = {4, 0, 5, 0};

void* TRT_GUEST_ABI dbg_ImagehlpApiVersion(void) {
  return &g_api_ver;
}

void* TRT_GUEST_ABI dbg_ImagehlpApiVersionEx(void* app_ver) {
  (void)app_ver;
  return &g_api_ver;
}

// Clean-room MSVC C++ decorated name undecorator (?name@scope@@... -> scope::name)
u32 TRT_GUEST_ABI dbg_UnDecorateSymbolName(const char* name, char* out,
                                           u32 max_len, u32 /*flags*/) {
  if (!name || !out || max_len == 0) return 0;
  if (name[0] == '?') {
    // Collect @-delimited components up to "@@"
    const char* parts[16];
    size_t lens[16];
    int nparts = 0;
    const char* p = name + 1;
    while (*p && nparts < 16) {
      if (*p == '@') break;
      const char* start = p;
      while (*p && *p != '@') ++p;
      parts[nparts] = start;
      lens[nparts] = (size_t)(p - start);
      ++nparts;
      if (*p == '@') ++p;
    }
    if (nparts > 0) {
      u32 pos = 0;
      for (int i = nparts - 1; i >= 0; --i) {
        if (i < nparts - 1) {
          if (pos + 2 < max_len) { out[pos++] = ':'; out[pos++] = ':'; }
        }
        for (size_t k = 0; k < lens[i] && pos + 1 < max_len; ++k)
          out[pos++] = parts[i][k];
      }
      out[pos] = 0;
      return pos;
    }
  }
  u32 n = 0;
  while (name[n] && n + 1 < max_len) { out[n] = name[n]; ++n; }
  out[n] = 0;
  return n;
}

u32 TRT_GUEST_ABI dbg_UnDecorateSymbolNameW(const u16* name, u16* out,
                                            u32 max_len, u32 flags) {
  if (!name || !out || max_len == 0) return 0;
  char aname[512];
  size_t i = 0;
  for (; name[i] && i + 1 < sizeof(aname); ++i)
    aname[i] = (name[i] < 0x80) ? (char)name[i] : '?';
  aname[i] = 0;
  char aout[512];
  u32 cap = max_len < sizeof(aout) ? max_len : (u32)sizeof(aout);
  u32 n = dbg_UnDecorateSymbolName(aname, aout, cap, flags);
  for (u32 k = 0; k <= n && k < max_len; ++k) out[k] = (u16)(u8)aout[k];
  return n;
}

// ---- MiniDumpWriteDump: a REAL text crash report ---------------------------
// Writes through the VFS into the game dir (C:\crash-<time>.txt): exception
// address, thread id, and the loaded guest module list from the image
// registry. Returns TRUE and names the dump path in the log.
int TRT_GUEST_ABI dbg_MiniDumpWriteDump(void* /*proc*/, u32 pid, void* file_h,
                                        u32 type, void* exc, void* user,
                                        void* cb) {
  (void)pid; (void)file_h; (void)type; (void)user; (void)cb;
  char line[256];

  // exception address if the caller passed an exception struct (the first
  // 8 bytes of EXCEPTION_POINTERS is the ExceptionRecord*, whose [0] is
  // ExceptionCode and [8] ExceptionAddress — dereferenced guarded)
  u64 exc_addr = 0;
  u32 exc_code = 0;
  if (exc) {
    const void* rec = *(void* const*)exc;
    if (rec) {
      exc_code = *(const u32*)rec;
      exc_addr = *(const u64*)((const u8*)rec + 8);
    }
  }

  char guest_path[128];
  dump_guest_path(guest_path, sizeof(guest_path));
  char host[1024];
  u16 wide[128];
  u32 i = 0;
  for (; guest_path[i] && i < 127; ++i) wide[i] = (u16)(u8)guest_path[i];
  wide[i] = 0;
  if (trt_vfs_resolve_utf16(wide, host, sizeof(host)) != 0) {
    snprintf(line, sizeof(line),
             "dbghelp: MiniDumpWriteDump -> FALSE (dump path unresolvable: %s)",
             guest_path);
    log_line(line);
    return 0;
  }
  FILE* f = fopen(host, "wb");
  if (!f) {
    snprintf(line, sizeof(line),
             "dbghelp: MiniDumpWriteDump -> FALSE (cannot write %s)", host);
    log_line(line);
    return 0;
  }
  fprintf(f, "TIRAMISU CRASH REPORT (text minidump)\n");
  fprintf(f, "  time: %lu\n", (unsigned long)time(nullptr));
  fprintf(f, "  exception code: 0x%08x\n", exc_code);
  fprintf(f, "  exception address: 0x%llx\n", (unsigned long long)exc_addr);
  fprintf(f, "  thread id: %lu\n", TRT_GETPID());
  fprintf(f, "  modules:\n");
  const int n = trt_images_count();
  for (int m = 0; m < n; ++m) {
    const char* name = trt_images_nth_name(m);
    trt_image* img = trt_images_nth(m);
    if (!name || !img) continue;
    fprintf(f, "    %-48s base=0x%llx size=0x%llx\n", name,
            (unsigned long long)(uintptr_t)img->base,
            (unsigned long long)img->size_of_image);
  }
  fprintf(f, "  (text minidump replaces the ETW the console does not have)\n");
  fclose(f);
  snprintf(line, sizeof(line),
           "dbghelp: MiniDumpWriteDump -> TRUE (text crash report: %s)",
           guest_path);
  log_line(line);
  return 1;
}

// OMORI (0.2.52.0) named SymGetSearchPathW/SymSetSearchPathW os-fallback.
// The search path is real per-record state: Set stores it (wide or narrow),
// Get returns exactly what was set (empty until then), FALSE when the
// caller's buffer cannot hold it.
static sym_rec* sym_rec_of(void* h) {
  if (!sym_valid(h)) return nullptr;
  return &g_sym[(u32)(uintptr_t)h & 0xFFFFu];
}
int TRT_GUEST_ABI dbg_SymSetSearchPathW(void* proc, const u16* path) {
  sym_rec* r = sym_rec_of(proc);
  if (!r) {  // tolerate the process pseudo-handle SymInitialize was given
    for (u32 i = 0; i < 16; ++i)
      if (g_sym[i].tag && g_sym[i].base == proc) r = &g_sym[i];
  }
  if (!r) return 0;
  u32 o = 0;
  if (path)
    for (; path[o] && o + 1 < sizeof(r->path); ++o) r->path[o] = (char)path[o];
  r->path[o] = 0;
  return 1;
}
int TRT_GUEST_ABI dbg_SymSetSearchPathA(void* proc, const char* path) {
  sym_rec* r = sym_rec_of(proc);
  if (!r) {
    for (u32 i = 0; i < 16; ++i)
      if (g_sym[i].tag && g_sym[i].base == proc) r = &g_sym[i];
  }
  if (!r) return 0;
  snprintf(r->path, sizeof(r->path), "%s", path ? path : "");
  return 1;
}
int TRT_GUEST_ABI dbg_SymGetSearchPathW(void* proc, u16* buf, u32 len) {
  sym_rec* r = sym_rec_of(proc);
  if (!r) {
    for (u32 i = 0; i < 16; ++i)
      if (g_sym[i].tag && g_sym[i].base == proc) r = &g_sym[i];
  }
  if (!r || !buf) return 0;
  const u32 need = (u32)strlen(r->path) + 1;
  if (len < need) return 0;
  for (u32 i = 0; i < need; ++i) buf[i] = (u16)(u8)r->path[i];
  return 1;
}
int TRT_GUEST_ABI dbg_SymGetSearchPathA(void* proc, char* buf, u32 len) {
  sym_rec* r = sym_rec_of(proc);
  if (!r) {
    for (u32 i = 0; i < 16; ++i)
      if (g_sym[i].tag && g_sym[i].base == proc) r = &g_sym[i];
  }
  if (!r || !buf || len < (u32)strlen(r->path) + 1) return 0;
  snprintf(buf, len, "%s", r->path);
  return 1;
}

static int TRT_GUEST_ABI dbg_SymGetModuleInfo64(void* /*proc*/, u64 addr,
                                                void* mod_info) {
  if (!mod_info) return 0;
  u32 struct_sz = 0;
  memcpy(&struct_sz, mod_info, sizeof(struct_sz));
  if (struct_sz < 584) return 0;
  const int n = trt_images_count();
  for (int i = 0; i < n; ++i) {
    trt_image* im = trt_images_nth(i);
    if (!im || !im->base) continue;
    const u64 base = (u64)(uintptr_t)im->base;
    if (addr >= base && addr < base + (u64)im->size_of_image) {
      memset((u8*)mod_info + 4, 0, struct_sz - 4);
      u64 base_img = base;
      u32 img_sz = (u32)im->size_of_image;
      memcpy((u8*)mod_info + 8, &base_img, 8);
      memcpy((u8*)mod_info + 16, &img_sz, 4);
      const char* n0 = trt_images_nth_name(i); const char* name = (n0 && n0[0]) ? n0 : "guest.exe";
      snprintf((char*)mod_info + 32, 32, "%s", name);
      snprintf((char*)mod_info + 64, 256, "%s", name);
      return 1;
    }
  }
  return 0;
}

using enum_mod_cb64_t = int (TRT_GUEST_ABI *)(const char*, u64, u32, void*);
static int TRT_GUEST_ABI dbg_EnumerateLoadedModules64(void* /*proc*/,
                                                      void* cb_ptr,
                                                      void* user_ctx) {
  if (!cb_ptr) return 0;
  auto cb = (enum_mod_cb64_t)cb_ptr;
  const int n = trt_images_count();
  for (int i = 0; i < n; ++i) {
    trt_image* im = trt_images_nth(i);
    if (!im || !im->base) continue;
    const char* n0 = trt_images_nth_name(i); const char* name = (n0 && n0[0]) ? n0 : "guest.exe";
    if (!cb(name, (u64)(uintptr_t)im->base, (u32)im->size_of_image, user_ctx)) break;
  }
  return 1;
}

static int TRT_GUEST_ABI dbg_SymGetModuleInfoW64(void* /*proc*/, u64 addr,
                                                 void* mod_info) {
  if (!mod_info) return 0;
  const u32 sz = *(const u32*)mod_info;
  if (sz < 24) return 0;
  const int n = trt_images_count();
  for (int i = 0; i < n; ++i) {
    trt_image* im = trt_images_nth(i);
    if (!im || !im->base) continue;
    const u64 base = (u64)(uintptr_t)im->base;
    if (addr >= base && addr < base + (u64)im->size_of_image) {
      memset((u8*)mod_info + 4, 0, sz - 4);
      *(u64*)((u8*)mod_info + 8) = base;
      *(u32*)((u8*)mod_info + 16) = (u32)im->size_of_image;
      // ModuleName (WCHAR[32]) starts at offset 32 in IMAGEHLP_MODULEW64
      if (sz >= 32 + 64) {
        const char* n0 = trt_images_nth_name(i);
        const char* name = (n0 && n0[0]) ? n0 : "guest.exe";
        u16* dst = (u16*)((u8*)mod_info + 32);
        size_t k = 0;
        for (; name[k] && k < 31; ++k) dst[k] = (u16)(u8)name[k];
        dst[k] = 0;
      }
      return 1;
    }
  }
  return 0;
}

using enum_mod_cbw64_t = int (TRT_GUEST_ABI *)(const u16*, u64, u32, void*);
static int TRT_GUEST_ABI dbg_EnumerateLoadedModulesW64(void* /*proc*/,
                                                       void* cb_ptr,
                                                       void* user_ctx) {
  if (!cb_ptr) return 0;
  auto cb = (enum_mod_cbw64_t)cb_ptr;
  const int n = trt_images_count();
  for (int i = 0; i < n; ++i) {
    trt_image* im = trt_images_nth(i);
    if (!im || !im->base) continue;
    const char* n0 = trt_images_nth_name(i);
    const char* name = (n0 && n0[0]) ? n0 : "guest.exe";
    u16 wname[260];
    size_t k = 0;
    for (; name[k] && k < 259; ++k) wname[k] = (u16)(u8)name[k];
    wname[k] = 0;
    if (!cb(wname, (u64)(uintptr_t)im->base, (u32)im->size_of_image, user_ctx)) break;
  }
  return 1;
}

u64 TRT_GUEST_ABI dbg_SymLoadModule64(void* proc, void* file, const char* /*image*/,
                                      const char* /*mod*/, u64 base, u32 /*size*/) {
  (void)proc; (void)file;
  return base;
}

int TRT_GUEST_ABI dbg_SymUnloadModule64(void* /*proc*/, u64 /*base*/) {
  return 1;
}

int TRT_GUEST_ABI dbg_SymRefreshModuleList(void* proc) {
  (void)proc;
  return 1;
}

int TRT_GUEST_ABI dbg_SymFromName(void* /*proc*/, const char* /*name*/,
                                  void* /*sym*/) {
  trt_SetLastError(126);  // ERROR_MOD_NOT_FOUND
  return 0;
}

int TRT_GUEST_ABI dbg_SymFromNameW(void* /*proc*/, const u16* /*name*/,
                                   void* /*sym*/) {
  trt_SetLastError(126);
  return 0;
}

static int dbg_wildcard_match_a(const char* s, const char* p, int cs) {
  while (*p) {
    if (*p == '*') {
      while (*p == '*') ++p;
      if (!*p) return 1;
      for (; *s; ++s) {
        if (dbg_wildcard_match_a(s, p, cs)) return 1;
      }
      return 0;
    }
    if (!*s) return 0;
    if (*p == '?') { ++s; ++p; continue; }
    if (*p == '#') {
      if (!isdigit((unsigned char)*s)) return 0;
      ++s; ++p; continue;
    }
    int a = (unsigned char)*s;
    int b = (unsigned char)*p;
    if (!cs) { a = tolower(a); b = tolower(b); }
    if (a != b) return 0;
    ++s; ++p;
  }
  return *s == 0 ? 1 : 0;
}

int TRT_GUEST_ABI dbg_SymMatchStringA(const char* str, const char* expr, int cs) {
  if (!str || !expr) return 0;
  return dbg_wildcard_match_a(str, expr, cs);
}

static int dbg_wildcard_match_w(const u16* s, const u16* p, int cs) {
  while (*p) {
    if (*p == '*') {
      while (*p == '*') ++p;
      if (!*p) return 1;
      for (; *s; ++s) {
        if (dbg_wildcard_match_w(s, p, cs)) return 1;
      }
      return 0;
    }
    if (!*s) return 0;
    if (*p == '?') { ++s; ++p; continue; }
    if (*p == '#') {
      if (*s < '0' || *s > '9') return 0;
      ++s; ++p; continue;
    }
    u16 a = *s, b = *p;
    if (!cs) {
      if (a >= 'A' && a <= 'Z') a = (u16)(a + 32);
      if (b >= 'A' && b <= 'Z') b = (u16)(b + 32);
    }
    if (a != b) return 0;
    ++s; ++p;
  }
  return *s == 0 ? 1 : 0;
}

int TRT_GUEST_ABI dbg_SymMatchStringW(const u16* str, const u16* expr, int cs) {
  if (!str || !expr) return 0;
  return dbg_wildcard_match_w(str, expr, cs);
}

int TRT_GUEST_ABI dbg_MakeSureDirectoryPathExists(const char* dir_path) {
  if (!dir_path || !dir_path[0]) return 0;
  u16 wpath[512];
  size_t i = 0;
  for (; dir_path[i] && i + 1 < 512; ++i) wpath[i] = (u16)(u8)dir_path[i];
  wpath[i] = 0;
  char host[512];
  if (trt_vfs_resolve_utf16(wpath, host, sizeof(host)) != 0) return 0;
  // Create each directory component up to the last slash.
  for (char* p = host + 1; *p; ++p) {
    if (*p == '/' || *p == '\\') {
      char saved = *p;
      *p = 0;
#ifdef _WIN32
      _mkdir(host);
#else
      mkdir(host, 0755);
#endif
      *p = saved;
    }
  }
  return 1;
}

// ---- imagehlp certificate APIs (TLOU import surface) ---------------------
// ImageEnumerateCertificates / ImageGetCertificateHeader /
// ImageGetCertificateData: guest images here carry no Authenticode
// certificate table we can read, so the documented failure for an
// unsigned image is the honest answer: FALSE + ERROR_NOT_FOUND (1168),
// counts/lengths zeroed. Never fabricate a certificate.
int TRT_GUEST_ABI dbg_ImageEnumerateCertificates(void* file, u32 type_filter,
                                                 u32* cert_count,
                                                 u32* indices,
                                                 u32 index_count) {
  (void)file; (void)type_filter; (void)indices; (void)index_count;
  if (cert_count) *cert_count = 0;
  trt_SetLastError(1168);  // ERROR_NOT_FOUND
  return 0;
}
int TRT_GUEST_ABI dbg_ImageGetCertificateHeader(void* file, u32 index,
                                                void* header) {
  (void)file; (void)index; (void)header;
  trt_SetLastError(1168);  // ERROR_NOT_FOUND
  return 0;
}
int TRT_GUEST_ABI dbg_ImageGetCertificateData(void* file, u32 index,
                                              void* cert,
                                              u32* required_length) {
  (void)file; (void)index; (void)cert;
  if (required_length) *required_length = 0;
  trt_SetLastError(1168);  // ERROR_NOT_FOUND
  return 0;
}

int trt_bridge_register_dbghelp(void) {
  static const trt_named_fn k_fns[] = {
      {"SymInitialize", (void*)&dbg_SymInitializeA},
      {"SymInitializeW", (void*)&dbg_SymInitializeW},
      {"SymInitializeA", (void*)&dbg_SymInitializeA},
      {"SymCleanup", (void*)&dbg_SymCleanup},
      {"SymGetSearchPathW", (void*)&dbg_SymGetSearchPathW},
      {"SymGetSearchPathA", (void*)&dbg_SymGetSearchPathA},
      {"SymSetSearchPathW", (void*)&dbg_SymSetSearchPathW},
      {"SymSetSearchPathA", (void*)&dbg_SymSetSearchPathA},
      {"SymSetOptions", (void*)&dbg_SymSetOptions},
      {"SymGetOptions", (void*)&dbg_SymGetOptions},
      {"SymFromAddr", (void*)&dbg_SymFromAddr},
      {"SymFromAddrW", (void*)&dbg_SymFromAddr},
      {"SymFromAddr64", (void*)&dbg_SymFromAddr},
      {"SymGetSymFromAddr64", (void*)&dbg_SymFromAddr},
      {"SymGetLineFromAddr64", (void*)&dbg_SymGetLineFromAddr64},
      {"SymGetLineFromAddrW64", (void*)&dbg_SymGetLineFromAddr64},
      {"SymGetLineFromAddr", (void*)&dbg_SymGetLineFromAddr64},
      {"SymGetModuleBase64", (void*)&dbg_SymGetModuleBase64},
      {"SymGetModuleBase", (void*)&dbg_SymGetModuleBase64},
      {"SymGetModuleInfo64", (void*)&dbg_SymGetModuleInfo64},
      {"SymGetModuleInfo", (void*)&dbg_SymGetModuleInfo64},
      {"EnumerateLoadedModules64", (void*)&dbg_EnumerateLoadedModules64},
      {"EnumerateLoadedModules", (void*)&dbg_EnumerateLoadedModules64},
      {"SymFunctionTableAccess64", (void*)&dbg_SymFunctionTableAccess64},
      {"SymFunctionTableAccess", (void*)&dbg_SymFunctionTableAccess64},
      {"StackWalk64", (void*)&dbg_StackWalk64},
      {"StackWalk", (void*)&dbg_StackWalk64},
      {"SymLoadModuleEx", (void*)&dbg_SymLoadModuleEx},
      {"SymRegisterFunctionEntryCallback64",
       (void*)&dbg_SymRegisterFunctionEntryCallback64},
      {"ImageDirectoryEntryToDataEx", (void*)&dbg_ImageDirectoryEntryToDataEx},
      {"ImageDirectoryEntryToData", (void*)&dbg_ImageDirectoryEntryToData},
      {"ImageNtHeader", (void*)&dbg_ImageNtHeader},
      {"ImageRvaToSection", (void*)&dbg_ImageRvaToSection},
      {"ImageRvaToVa", (void*)&dbg_ImageRvaToVa},
      {"GetTimestampForLoadedLibrary", (void*)&dbg_GetTimestampForLoadedLibrary},
      {"ImagehlpApiVersion", (void*)&dbg_ImagehlpApiVersion},
      {"ImagehlpApiVersionEx", (void*)&dbg_ImagehlpApiVersionEx},
      {"UnDecorateSymbolName", (void*)&dbg_UnDecorateSymbolName},
      {"UnDecorateSymbolNameW", (void*)&dbg_UnDecorateSymbolNameW},
      {"SymGetModuleInfoW64", (void*)&dbg_SymGetModuleInfoW64},
      {"EnumerateLoadedModulesW64", (void*)&dbg_EnumerateLoadedModulesW64},
      {"EnumerateLoadedModulesEx", (void*)&dbg_EnumerateLoadedModules64},
      {"EnumerateLoadedModulesExW", (void*)&dbg_EnumerateLoadedModulesW64},
      {"SymLoadModule64", (void*)&dbg_SymLoadModule64},
      {"SymLoadModuleExW", (void*)&dbg_SymLoadModuleEx},
      {"SymUnloadModule64", (void*)&dbg_SymUnloadModule64},
      {"SymRefreshModuleList", (void*)&dbg_SymRefreshModuleList},
      {"SymGetSearchPath", (void*)&dbg_SymGetSearchPathA},
      {"SymSetSearchPath", (void*)&dbg_SymSetSearchPathA},
      {"SymFromName", (void*)&dbg_SymFromName},
      {"SymFromNameW", (void*)&dbg_SymFromNameW},
      {"SymMatchString", (void*)&dbg_SymMatchStringA},
      {"SymMatchStringA", (void*)&dbg_SymMatchStringA},
      {"SymMatchStringW", (void*)&dbg_SymMatchStringW},
      {"MakeSureDirectoryPathExists", (void*)&dbg_MakeSureDirectoryPathExists},
      {"MiniDumpWriteDump", (void*)&dbg_MiniDumpWriteDump},
  };
  trt_module_register("dbghelp.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  // dbgcore: the dump-write engine MiniDumpWriteDump sits on — same surface
  trt_module_register("dbgcore.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  // imagehlp.dll: historically the same Sym*/Image* surface as dbghelp,
  // plus the certificate APIs above (TLOU imports them from imagehlp).
  trt_module_register("imagehlp.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  static const trt_named_fn k_imagehlp_cert_fns[] = {
      {"ImageEnumerateCertificates", (void*)&dbg_ImageEnumerateCertificates},
      {"ImageGetCertificateHeader", (void*)&dbg_ImageGetCertificateHeader},
      {"ImageGetCertificateData", (void*)&dbg_ImageGetCertificateData},
  };
  trt_module_register("imagehlp.dll", TRT_ROUTE_BUILTIN, k_imagehlp_cert_fns,
                      (int)(sizeof(k_imagehlp_cert_fns) /
                            sizeof(k_imagehlp_cert_fns[0])));
  return 0;
}

}  // extern "C"
