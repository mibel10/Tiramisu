// tiramisu/src/trt/x86_mfc.inc
// PE32 MFC/ATL lane (R15 slice 1), included by x86_bridge.cpp.
//
// The 64-bit host thunks in bridge_mfc.cpp must never run for a 32-bit
// guest (guest pointers are 32-bit VAs, `this` arrives in ECX for
// __thiscall). This handler implements the same CStringA/CStringW core
// over guest memory with the 32-bit CStringData layout
// { u32 pStringMgr; i32 nDataLength; i32 nAllocLength; i32 nRefs;
//   chars... } so guest inline GetLength()/GetString() read true values.
// pStringMgr points at a zeroed guest block: guest inline calls through
// the IAtlStringMgr vtable are parked (they would need trap VAs in the
// vtable), everything routed through imported methods is real.
//
// CWnd/CDialog creation and ATL COM registration are the same named
// failures as the PE64 bridge. ATL COM-pointer helpers cannot call guest
// vtables synchronously from the trap lane, so on PE32 they are named
// E_NOTIMPL failures (real on PE64); AtlGetVersion and the HIMETRIC
// conversions are real here too.
namespace {

bool mfc_mod(const char* module) {
  return mod_eq(module, "mfc140") || mod_eq(module, "mfc140u");
}

struct Mfc32 {
  x86_context* ctx;
  int cs;  // char size 1 or 2
  uint32_t nil_chars() {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.mfc_nil_va) {
      uint32_t va = x86_guest_alloc(ctx, 32, 1);
      if (!va) return 0;
      // header at va, chars at va+16; refs locked-negative
      x86_mem_write32(ctx, va + 0, mgr_va());
      x86_mem_write32(ctx, va + 4, 0);
      x86_mem_write32(ctx, va + 8, 0);
      x86_mem_write32(ctx, va + 12, 0xFFFFFFFFu);
      st.mfc_nil_va = va + 16;
    }
    return st.mfc_nil_va;
  }
  uint32_t mgr_va() {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.mfc_mgr_va) st.mfc_mgr_va = x86_guest_alloc(ctx, 32, 1);
    return st.mfc_mgr_va;
  }
  uint8_t* mem(uint32_t va) { return ctx->mem.base + va; }
  uint32_t psz_of(uint32_t obj) { return obj ? x86_mem_read32(ctx, obj) : 0; }
  void set_psz(uint32_t obj, uint32_t psz) {
    if (obj) x86_mem_write32(ctx, obj, psz);
  }
  // header fields of the data block behind psz (0 when none)
  int32_t len_of_psz(uint32_t psz) {
    return psz ? (int32_t)x86_mem_read32(ctx, psz - 12) : 0;
  }
  int32_t alloc_of_psz(uint32_t psz) {
    return psz ? (int32_t)x86_mem_read32(ctx, psz - 8) : 0;
  }
  int32_t refs_of_psz(uint32_t psz) {
    return psz ? (int32_t)x86_mem_read32(ctx, psz - 4) : 0;
  }
  int length(uint32_t obj) { return len_of_psz(psz_of(obj)); }
  void release_psz(uint32_t psz) {
    if (!psz || psz == nil_chars()) return;
    int32_t refs = refs_of_psz(psz);
    if (refs < 0) return;
    if (refs <= 1) {
      x86_guest_free(ctx, psz - 16);
    } else {
      x86_mem_write32(ctx, psz - 4, (uint32_t)(refs - 1));
    }
  }
  uint32_t alloc_psz(int nchars) {
    if (nchars < 0) nchars = 0;
    uint32_t va = x86_guest_alloc(
        ctx, 16 + (uint32_t)(nchars + 1) * (uint32_t)cs, 1);
    if (!va) return 0;
    x86_mem_write32(ctx, va + 0, mgr_va());
    x86_mem_write32(ctx, va + 4, 0);
    x86_mem_write32(ctx, va + 8, (uint32_t)nchars);
    x86_mem_write32(ctx, va + 12, 1);
    return va + 16;
  }
  bool prepare(uint32_t obj, int need) {
    uint32_t psz = psz_of(obj);
    if (psz && psz != nil_chars() && refs_of_psz(psz) == 1 &&
        alloc_of_psz(psz) >= need)
      return true;
    int old_len = len_of_psz(psz);
    int cap = need > old_len ? need : old_len;
    if (cap < 16) cap = 16;
    uint32_t npsz = alloc_psz(cap);
    if (!npsz) return false;
    if (psz && old_len > 0)
      memcpy(mem(npsz), mem(psz), (size_t)old_len * (size_t)cs);
    x86_mem_write32(ctx, npsz - 12, (uint32_t)old_len);
    release_psz(psz);
    set_psz(obj, npsz);
    return true;
  }
  int cstr_len(uint32_t va, int charsize) {
    if (!va) return 0;
    int n = 0;
    if (charsize == 1) {
      while (ctx->mem.base[va + n]) ++n;
    } else {
      while (x86_mem_read16(ctx, va + (uint32_t)n * 2)) ++n;
    }
    return n;
  }
  void set_chars(uint32_t obj, uint32_t src, int n, int src_cs) {
    if (!src) n = 0;
    if (n < 0) n = cstr_len(src, src_cs);
    if (!prepare(obj, n)) return;
    uint32_t psz = psz_of(obj);
    if (src_cs == cs) {
      if (n > 0) memcpy(mem(psz), mem(src), (size_t)n * (size_t)cs);
    } else {
      for (int i = 0; i < n; ++i) {
        uint32_t c = src_cs == 1 ? ctx->mem.base[src + i]
                                 : x86_mem_read16(ctx, src + (uint32_t)i * 2);
        if (cs == 1)
          ctx->mem.base[psz + i] = (uint8_t)c;
        else
          x86_mem_write16(ctx, psz + (uint32_t)i * 2, (uint16_t)c);
      }
    }
    x86_mem_write32(ctx, psz - 12, (uint32_t)n);
    memset(mem(psz) + (size_t)n * (size_t)cs, 0, (size_t)cs);
  }
  void append_chars(uint32_t obj, uint32_t src, int n) {
    if (!src || n <= 0) return;
    int old = length(obj);
    // snapshot: src may alias obj
    std::vector<uint8_t> tmp(mem(src), mem(src) + (size_t)n * (size_t)cs);
    if (!prepare(obj, old + n)) return;
    uint32_t psz = psz_of(obj);
    memcpy(mem(psz) + (size_t)old * (size_t)cs, tmp.data(), tmp.size());
    x86_mem_write32(ctx, psz - 12, (uint32_t)(old + n));
    memset(mem(psz) + (size_t)(old + n) * (size_t)cs, 0, (size_t)cs);
  }
  void init_empty(uint32_t obj) { set_psz(obj, nil_chars()); }
  void init_copy(uint32_t obj, uint32_t src_obj) {
    uint32_t psz = psz_of(src_obj);
    if (!psz || psz == nil_chars()) {
      init_empty(obj);
      return;
    }
    if (refs_of_psz(psz) < 0) {
      init_empty(obj);
      set_chars(obj, psz, len_of_psz(psz), cs);
      return;
    }
    x86_mem_write32(ctx, psz - 4, (uint32_t)(refs_of_psz(psz) + 1));
    set_psz(obj, psz);
  }
};

bool sym_has(const char* s, const char* p) { return strstr(s, p) != nullptr; }
bool sym_ends(const char* s, const char* suf) {
  size_t a = strlen(s), b = strlen(suf);
  return a >= b && strcmp(s + a - b, suf) == 0;
}

void mfc32_log(x86_context* ctx, const char* what) {
  if (!ctx->log) return;
  char buf[256];
  snprintf(buf, sizeof(buf),
           "x86_bridge: MFC/ATL unsupported (NOT SUPPORTED): %s", what);
  ctx->log(buf);
}

int x86_special_mfc_atl(x86_context* ctx, const char* module,
                        const char* symbol, const uint32_t* args,
                        uint32_t* out) {
  const bool is_mfc = mfc_mod(module);
  const bool is_atl = mod_eq(module, "atl140");
  if (!is_mfc && !is_atl) return 0;
  const uint32_t self = ctx->regs.ecx;

  if (is_atl && symbol[0] != '?') {
    // ATL C surface on PE32.
    if (sym_eq(symbol, "AtlGetVersion")) {
      *out = 0x0E00;
      return 1;
    }
    if (sym_eq(symbol, "AtlHiMetricToPixel") ||
        sym_eq(symbol, "AtlPixelToHiMetric")) {
      const bool to_px = sym_eq(symbol, "AtlHiMetricToPixel");
      if (args[0] && args[1]) {
        for (int i = 0; i < 2; ++i) {
          int32_t v = (int32_t)x86_mem_read32(ctx, args[0] + i * 4);
          int32_t r = to_px ? (int32_t)((int64_t)v * 96 / 2540)
                            : (int32_t)((int64_t)v * 2540 / 96);
          x86_mem_write32(ctx, args[1] + i * 4, (uint32_t)r);
        }
      }
      *out = 0;
      return 1;
    }
    if (sym_eq(symbol, "DllCanUnloadNow")) {
      *out = 0;  // S_OK: no COM objects held
      return 1;
    }
    if (sym_eq(symbol, "DllGetClassObject") ||
        sym_eq(symbol, "AtlComModuleGetClassObject")) {
      uint32_t ppv = sym_eq(symbol, "DllGetClassObject") ? args[2] : args[3];
      if (ppv) x86_mem_write32(ctx, ppv, 0);
      mfc32_log(ctx, "DllGetClassObject/AtlComModuleGetClassObject");
      *out = 0x80040154u;  // REGDB_E_CLASSNOTREG
      return 1;
    }
    if (sym_eq(symbol, "AtlWinModuleInit")) {
      *out = 0;
      return 1;
    }
    // Everything else (registration, ActiveX hosting, COM-pointer
    // helpers that would need guest vtable calls, persistence):
    // named E_NOTIMPL / FALSE, never fake success.
    mfc32_log(ctx, symbol);
    *out = (strncmp(symbol, "AtlAx", 5) == 0 &&
            strstr(symbol, "DialogBox") != nullptr)
               ? 0xFFFFFFFFu
               : 0x80004001u;  // E_NOTIMPL
    if (sym_eq(symbol, "AtlAxWinInit") || sym_eq(symbol, "AtlCreateTargetDC") ||
        sym_eq(symbol, "AtlAxCreateDialogA") ||
        sym_eq(symbol, "AtlAxCreateDialogW") ||
        sym_eq(symbol, "AtlWaitWithMessageLoop") ||
        sym_eq(symbol, "AtlWinModuleExtractCreateWndData"))
      *out = 0;
    return 1;
  }

  if (symbol[0] != '?') {
    // MFC Dll* COM-server exports.
    if (sym_eq(symbol, "DllCanUnloadNow")) {
      *out = 0;
      return 1;
    }
    if (sym_eq(symbol, "DllGetClassObject")) {
      if (args[2]) x86_mem_write32(ctx, args[2], 0);
      mfc32_log(ctx, "DllGetClassObject (MFC)");
      *out = 0x80040154u;
      return 1;
    }
    mfc32_log(ctx, symbol);
    *out = 0x80004001u;
    return 1;
  }

  // Mangled C++ names.
  const bool is_str = sym_has(symbol, "CSimpleStringT@") ||
                      sym_has(symbol, "CStringT@");
  if (!is_str) {
    // CWnd/CDialog/CWinApp/ATL-module classes: ctor returns this,
    // DoModal -1, everything else named-fail 0.
    if (strncmp(symbol, "??0", 3) == 0) {
      if (self) x86_mem_write32(ctx, self, 0);  // no guest vtable to give
      *out = self;
      return 1;
    }
    if (sym_has(symbol, "?DoModal@CDialog@@")) {
      mfc32_log(ctx, "CDialog::DoModal");
      *out = 0xFFFFFFFFu;
      return 1;
    }
    if (sym_has(symbol, "?InitInstance@") ||
        sym_has(symbol, "?PreCreateWindow@")) {
      *out = 1;  // documented defaults
      return 1;
    }
    if (sym_has(symbol, "?Run@CWinApp@@") ||
        sym_has(symbol, "?Run@CWinThread@@")) {
      mfc32_log(ctx, "CWinApp::Run");
      *out = 0xFFFFFFFFu;
      return 1;
    }
    mfc32_log(ctx, symbol);
    *out = 0;
    return 1;
  }

  Mfc32 m{ctx, 1};
  if (sym_has(symbol, "CSimpleStringT@_W@") || sym_has(symbol, "CStringT@_W"))
    m.cs = 2;
  const int ocs = m.cs == 1 ? 2 : 1;
  const bool simple = sym_has(symbol, "CSimpleStringT@");

  auto method_is = [&](const char* name) {
    size_t n = strlen(name);
    return symbol[0] == '?' && strncmp(symbol + 1, name, n) == 0 &&
           symbol[1 + n] == '@';
  };

  if (strncmp(symbol, "??0", 3) == 0) {
    if (simple) {
      if (sym_has(symbol, "IAtlStringMgr") &&
          (sym_has(symbol, "PBDH") || sym_has(symbol, "PB_WH"))) {
        m.init_empty(self);
        m.set_chars(self, args[0], (int32_t)args[1], m.cs);
      } else if (sym_has(symbol, "IAtlStringMgr") &&
                 (sym_has(symbol, "PBD") || sym_has(symbol, "PB_W"))) {
        m.init_empty(self);
        m.set_chars(self, args[0], -1, m.cs);
      } else if (sym_has(symbol, "IAtlStringMgr")) {
        m.init_empty(self);
      } else {
        m.init_copy(self, args[0]);
      }
    } else if (sym_ends(symbol, "@XZ")) {
      m.init_empty(self);
    } else if (sym_has(symbol, "ABV01")) {
      m.init_copy(self, args[0]);
    } else if (sym_has(symbol, "PBE@Z")) {
      m.init_empty(self);
      m.set_chars(self, args[0], -1, 1);
    } else if (sym_ends(symbol, "DH@Z") || sym_ends(symbol, "_WH@Z")) {
      m.init_empty(self);
      int n = (int32_t)args[1];
      if (n > 0 && m.prepare(self, n)) {
        uint32_t psz = m.psz_of(self);
        for (int i = 0; i < n; ++i) {
          if (m.cs == 1)
            ctx->mem.base[psz + i] = (uint8_t)args[0];
          else
            x86_mem_write16(ctx, psz + (uint32_t)i * 2, (uint16_t)args[0]);
        }
        x86_mem_write32(ctx, psz - 12, (uint32_t)n);
      }
    } else if (sym_ends(symbol, "PBDH@Z") || sym_ends(symbol, "PB_WH@Z")) {
      m.init_empty(self);
      m.set_chars(self, args[0], (int32_t)args[1], m.cs);
    } else if ((m.cs == 1 && sym_ends(symbol, "PB_W@Z")) ||
               (m.cs == 2 && sym_ends(symbol, "PBD@Z"))) {
      m.init_empty(self);
      m.set_chars(self, args[0], -1, ocs);
    } else {
      m.init_empty(self);
      m.set_chars(self, args[0], -1, m.cs);
    }
    *out = self;
    return 1;
  }
  if (strncmp(symbol, "??1", 3) == 0) {
    m.release_psz(m.psz_of(self));
    m.set_psz(self, m.nil_chars());
    *out = self;
    return 1;
  }
  if (strncmp(symbol, "??4", 3) == 0 || strncmp(symbol, "??Y", 3) == 0) {
    const bool append = symbol[2] == 'Y';
    if (sym_has(symbol, "ABV01")) {
      if (append) {
        uint32_t src = m.psz_of(args[0]);
        if (src) m.append_chars(self, src, m.len_of_psz(src));
      } else if (args[0] != self) {
        uint32_t src = m.psz_of(args[0]);
        if (src && src != m.nil_chars() && m.refs_of_psz(src) >= 0)
          x86_mem_write32(ctx, src - 4, (uint32_t)(m.refs_of_psz(src) + 1));
        m.release_psz(m.psz_of(self));
        m.set_psz(self, src ? src : m.nil_chars());
      }
    } else if (sym_has(symbol, "PBE@Z")) {
      if (append) {
        // operator+=(unsigned char*) does not exist; assign only
        m.set_chars(self, args[0], -1, 1);
      } else {
        m.set_chars(self, args[0], -1, 1);
      }
    } else if (sym_ends(symbol, "D@Z") || sym_ends(symbol, "_W@Z")) {
      uint32_t tmp = x86_guest_alloc(ctx, 4, 1);
      if (tmp) {
        if (m.cs == 1)
          ctx->mem.base[tmp] = (uint8_t)args[0];
        else
          x86_mem_write16(ctx, tmp, (uint16_t)args[0]);
        if (append)
          m.append_chars(self, tmp, 1);
        else
          m.set_chars(self, tmp, 1, m.cs);
        x86_guest_free(ctx, tmp);
      }
    } else if ((m.cs == 1 && sym_ends(symbol, "PB_W@Z")) ||
               (m.cs == 2 && sym_ends(symbol, "PBD@Z"))) {
      m.set_chars(self, args[0], -1, ocs);
    } else if (append) {
      m.append_chars(self, args[0], m.cstr_len(args[0], m.cs));
    } else {
      m.set_chars(self, args[0], -1, m.cs);
    }
    *out = self;
    return 1;
  }

  if (method_is("Append")) {
    if (sym_has(symbol, "ABV12")) {
      uint32_t src = m.psz_of(args[0]);
      if (src) m.append_chars(self, src, m.len_of_psz(src));
    } else {
      m.append_chars(self, args[0], (int32_t)args[1]);
    }
    *out = 0;
    return 1;
  }
  if (method_is("AppendChar")) {
    uint32_t tmp = x86_guest_alloc(ctx, 4, 1);
    if (tmp) {
      if (m.cs == 1)
        ctx->mem.base[tmp] = (uint8_t)args[0];
      else
        x86_mem_write16(ctx, tmp, (uint16_t)args[0]);
      m.append_chars(self, tmp, 1);
      x86_guest_free(ctx, tmp);
    }
    *out = 0;
    return 1;
  }
  if (method_is("Empty")) {
    m.release_psz(m.psz_of(self));
    m.set_psz(self, m.nil_chars());
    *out = 0;
    return 1;
  }
  if (method_is("GetBufferSetLength")) {
    int n = (int32_t)args[0];
    if (n < 0) n = 0;
    if (!m.prepare(self, n)) {
      *out = 0;
      return 1;
    }
    uint32_t psz = m.psz_of(self);
    x86_mem_write32(ctx, psz - 12, (uint32_t)n);
    memset(m.mem(psz) + (size_t)n * (size_t)m.cs, 0, (size_t)m.cs);
    *out = psz;
    return 1;
  }
  if (method_is("GetBuffer")) {
    int need = sym_ends(symbol, "XZ") ? 0 : (int32_t)args[0];
    int cur = m.length(self);
    if (need < cur) need = cur;
    *out = m.prepare(self, need) ? m.psz_of(self) : 0;
    return 1;
  }
  if (method_is("ReleaseBuffer") || method_is("ReleaseBufferSetLength")) {
    uint32_t psz = m.psz_of(self);
    if (psz && psz != m.nil_chars()) {
      int n = (int32_t)args[0];
      if (n < 0) n = m.cstr_len(psz, m.cs);
      if (n > m.alloc_of_psz(psz)) n = m.alloc_of_psz(psz);
      x86_mem_write32(ctx, psz - 12, (uint32_t)n);
      memset(m.mem(psz) + (size_t)n * (size_t)m.cs, 0, (size_t)m.cs);
    }
    *out = 0;
    return 1;
  }
  if (method_is("SetString")) {
    if (sym_ends(symbol, "H@Z"))
      m.set_chars(self, args[0], (int32_t)args[1], m.cs);
    else
      m.set_chars(self, args[0], -1, m.cs);
    *out = 0;
    return 1;
  }
  if (method_is("GetLength")) {
    *out = (uint32_t)m.length(self);
    return 1;
  }
  if (method_is("IsEmpty")) {
    *out = m.length(self) == 0 ? 1 : 0;
    return 1;
  }
  if (method_is("GetString")) {
    uint32_t psz = m.psz_of(self);
    *out = psz ? psz : m.nil_chars();
    return 1;
  }
  if (method_is("Truncate")) {
    int n = (int32_t)args[0];
    if (n >= 0 && n < m.length(self) && m.prepare(self, m.length(self))) {
      uint32_t psz = m.psz_of(self);
      x86_mem_write32(ctx, psz - 12, (uint32_t)n);
      memset(m.mem(psz) + (size_t)n * (size_t)m.cs, 0, (size_t)m.cs);
    }
    *out = 0;
    return 1;
  }
  if (method_is("Preallocate")) {
    if ((int32_t)args[0] > 0) m.prepare(self, (int32_t)args[0]);
    *out = 0;
    return 1;
  }
  if (method_is("FreeExtra")) {
    *out = 0;  // keeping the allocation is always correct
    return 1;
  }
  if (method_is("Compare") || method_is("CompareNoCase") ||
      method_is("Collate") || method_is("CollateNoCase")) {
    const bool nocase = method_is("CompareNoCase") ||
                        method_is("CollateNoCase");
    uint32_t a = m.psz_of(self) ? m.psz_of(self) : m.nil_chars();
    uint32_t b = args[0] ? args[0] : m.nil_chars();
    int r = 0;
    for (int i = 0;; ++i) {
      uint32_t ca = m.cs == 1 ? ctx->mem.base[a + i]
                              : x86_mem_read16(ctx, a + (uint32_t)i * 2);
      uint32_t cb = m.cs == 1 ? ctx->mem.base[b + i]
                              : x86_mem_read16(ctx, b + (uint32_t)i * 2);
      if (nocase) {
        ca = (uint32_t)tolower((int)ca);
        cb = (uint32_t)tolower((int)cb);
      }
      if (ca != cb || !ca) {
        r = (int)ca - (int)cb;
        break;
      }
    }
    *out = (uint32_t)r;
    return 1;
  }
  if (method_is("Find")) {
    int len = m.length(self);
    uint32_t a = m.psz_of(self) ? m.psz_of(self) : m.nil_chars();
    int start = (int32_t)args[1];
    if (start < 0) start = 0;
    int found = -1;
    if (sym_ends(symbol, "DH@Z") || sym_ends(symbol, "_WH@Z")) {
      for (int i = start; i < len; ++i) {
        uint32_t c = m.cs == 1 ? ctx->mem.base[a + i]
                               : x86_mem_read16(ctx, a + (uint32_t)i * 2);
        if (c == args[0]) {
          found = i;
          break;
        }
      }
    } else if (args[0]) {
      int slen = m.cstr_len(args[0], m.cs);
      for (int i = start; i + slen <= len; ++i) {
        if (memcmp(m.mem(a) + (size_t)i * (size_t)m.cs, m.mem(args[0]),
                   (size_t)slen * (size_t)m.cs) == 0) {
          found = i;
          break;
        }
      }
    }
    *out = (uint32_t)found;
    return 1;
  }
  if (method_is("Left") || method_is("Mid") || method_is("Right")) {
    // Return-by-value on x86: hidden sret pointer is the first stack
    // argument, explicit args follow.
    uint32_t sret = args[0];
    int len = m.length(self);
    uint32_t a = m.psz_of(self) ? m.psz_of(self) : m.nil_chars();
    int first = 0, count = 0;
    if (method_is("Left")) {
      count = (int32_t)args[1];
      if (count > len) count = len;
    } else if (method_is("Right")) {
      count = (int32_t)args[1];
      if (count > len) count = len;
      first = len - count;
    } else {
      first = (int32_t)args[1];
      count = (int32_t)args[2];
      if (first < 0) first = 0;
      if (first > len) first = len;
      if (count < 0 || first + count > len) count = len - first;
    }
    if (count < 0) count = 0;
    m.init_empty(sret);
    if (count > 0)
      m.set_chars(sret, a + (uint32_t)first * (uint32_t)m.cs, count, m.cs);
    *out = sret;
    return 1;
  }
  if (method_is("Tokenize") || method_is("SpanIncluding") ||
      method_is("SpanExcluding")) {
    // MFC remainder slice, real on PE32 like Left/Mid/Right: hidden
    // sret pointer is the first stack argument.
    uint32_t sret = args[0];
    uint32_t set_va = args[1];
    int len = m.length(self);
    uint32_t a = m.psz_of(self) ? m.psz_of(self) : m.nil_chars();
    auto char_at = [&](uint32_t va, int i) -> uint32_t {
      return m.cs == 1 ? ctx->mem.base[va + i]
                       : x86_mem_read16(ctx, va + (uint32_t)i * 2);
    };
    auto in_set = [&](uint32_t c) {
      if (!set_va) return false;
      for (int i = 0;; ++i) {
        uint32_t s = char_at(set_va, i);
        if (!s) return false;
        if (s == c) return true;
      }
    };
    m.init_empty(sret);
    if (method_is("Tokenize")) {
      int start = args[2] ? (int32_t)x86_mem_read32(ctx, args[2]) : -1;
      if (start < 0) start = 0;
      int i = start;
      while (i < len && in_set(char_at(a, i))) ++i;
      if (i >= len) {
        if (args[2]) x86_mem_write32(ctx, args[2], 0xFFFFFFFFu);
        *out = sret;
        return 1;
      }
      int j = i;
      while (j < len && !in_set(char_at(a, j))) ++j;
      m.set_chars(sret, a + (uint32_t)i * (uint32_t)m.cs, j - i, m.cs);
      if (args[2])
        x86_mem_write32(ctx, args[2],
                        j < len ? (uint32_t)(j + 1) : 0xFFFFFFFFu);
    } else {
      const bool including = method_is("SpanIncluding");
      int n = 0;
      while (n < len && in_set(char_at(a, n)) == including) ++n;
      if (n > 0) m.set_chars(sret, a, n, m.cs);
    }
    *out = sret;
    return 1;
  }
  if (method_is("ReverseFind")) {
    int len = m.length(self);
    uint32_t a = m.psz_of(self) ? m.psz_of(self) : m.nil_chars();
    int found = -1;
    for (int i = len - 1; i >= 0; --i) {
      uint32_t c = m.cs == 1 ? ctx->mem.base[a + i]
                             : x86_mem_read16(ctx, a + (uint32_t)i * 2);
      if (c == args[0]) {
        found = i;
        break;
      }
    }
    *out = (uint32_t)found;
    return 1;
  }
  if (method_is("Trim") || method_is("TrimLeft") ||
      method_is("TrimRight")) {
    const bool left = !method_is("TrimRight");
    const bool right = !method_is("TrimLeft");
    const bool by_set = sym_ends(symbol, "PBD@Z") ||
                        sym_ends(symbol, "PB_W@Z");
    const bool no_arg = sym_ends(symbol, "@XZ");
    int len = m.length(self);
    uint32_t a = m.psz_of(self) ? m.psz_of(self) : m.nil_chars();
    auto char_at = [&](uint32_t va, int i) -> uint32_t {
      return m.cs == 1 ? ctx->mem.base[va + i]
                       : x86_mem_read16(ctx, va + (uint32_t)i * 2);
    };
    auto hit = [&](uint32_t c) {
      if (no_arg) return c == ' ' || c == '\t' || c == '\r' || c == '\n';
      if (!by_set) return c == args[0];
      if (!args[0]) return false;
      for (int i = 0;; ++i) {
        uint32_t s = char_at(args[0], i);
        if (!s) return false;
        if (s == c) return true;
      }
    };
    int lo = 0, hi = len;
    if (left)
      while (lo < hi && hit(char_at(a, lo))) ++lo;
    if (right)
      while (hi > lo && hit(char_at(a, hi - 1))) --hi;
    if (lo > 0 || hi < len) {
      uint32_t tmp = x86_guest_alloc(ctx, (uint32_t)(hi - lo + 1) * 2, 1);
      if (tmp) {
        memcpy(m.mem(tmp), m.mem(a) + (size_t)lo * (size_t)m.cs,
               (size_t)(hi - lo) * (size_t)m.cs);
        m.set_chars(self, tmp, hi - lo, m.cs);
        x86_guest_free(ctx, tmp);
      }
    }
    *out = 0;
    return 1;
  }
  if (method_is("LoadString")) {
    mfc32_log(ctx, "CString::LoadString");
    m.release_psz(m.psz_of(self));
    m.set_psz(self, m.nil_chars());
    *out = 0;
    return 1;
  }
  if (method_is("Format") || method_is("AppendFormat") ||
      method_is("FormatV")) {
    // Format/AppendFormat are __cdecl members on x86: this is the first
    // stack argument. FormatV is __thiscall with a va_list pointer.
    const bool append = method_is("AppendFormat");
    const bool is_v = method_is("FormatV");
    uint32_t obj = is_v ? self : args[0];
    uint32_t fmt_va = is_v ? args[0] : args[1];
    const uint32_t* vargs = is_v ? nullptr : args + 2;
    uint32_t va_ptr = is_v ? args[1] : 0;
    // Narrow copy of the format string.
    std::string fmt;
    if (fmt_va) {
      if (m.cs == 1) {
        fmt = reinterpret_cast<const char*>(m.mem(fmt_va));
      } else {
        for (int i = 0;; ++i) {
          uint16_t c = x86_mem_read16(ctx, fmt_va + (uint32_t)i * 2);
          if (!c) break;
          fmt += (char)c;
        }
        // CStringW %s means wide; the CRT formatter reads %S as wide.
        for (size_t i = 0; i + 1 < fmt.size(); ++i)
          if (fmt[i] == '%' && fmt[i + 1] == 's') fmt[i + 1] = 'S';
      }
    }
    // Widen guest 32-bit vararg slots to Win64 slots, following the
    // format directives for 64-bit/double arguments. Pointers in %s/%S
    // are guest VAs; translate them to host pointers for the formatter.
    u64 slots[32] = {};
    size_t si = 0;
    auto next32 = [&]() -> uint32_t {
      uint32_t v = is_v ? x86_mem_read32(ctx, va_ptr) : vargs[si];
      if (is_v) va_ptr += 4;
      ++si;
      return v;
    };
    size_t out_i = 0;
    for (size_t i = 0; i < fmt.size() && out_i < 32; ++i) {
      if (fmt[i] != '%') continue;
      if (i + 1 < fmt.size() && fmt[i + 1] == '%') {
        ++i;
        continue;
      }
      size_t j = i + 1;
      bool wide64 = false;
      while (j < fmt.size() && strchr("-+ #0123456789.*", fmt[j])) {
        if (fmt[j] == '*') slots[out_i++] = next32();
        ++j;
      }
      if (fmt.compare(j, 3, "I64") == 0 || fmt.compare(j, 2, "ll") == 0) {
        wide64 = true;
        j += fmt[j] == 'I' ? 3 : 2;
      } else if (j < fmt.size() && strchr("hlI", fmt[j])) {
        ++j;
      }
      if (j >= fmt.size()) break;
      char conv = fmt[j];
      if (wide64 || strchr("fFeEgGaA", conv)) {
        uint64_t lo = next32();
        uint64_t hi = next32();
        slots[out_i++] = lo | (hi << 32);
      } else if (conv == 's' || conv == 'S' || conv == 'p') {
        uint32_t va = next32();
        slots[out_i++] =
            va ? (u64)(uintptr_t)(ctx->mem.base + va) : 0;
      } else {
        slots[out_i++] = next32();
      }
      i = j;
    }
    // Format through the shared CRT formatter.
    struct Ctx {
      const u64* s;
      size_t i;
    } fctx{slots, 0};
    auto next_u64 = [](void* u, bool) -> u64 {
      auto* c = static_cast<Ctx*>(u);
      return c->s[c->i++];
    };
    auto next_f64 = [](void* u) -> u64 {
      auto* c = static_cast<Ctx*>(u);
      return c->s[c->i++];
    };
    auto map_c = [](void*, u64 p) -> const char* {
      return reinterpret_cast<const char*>((uintptr_t)p);
    };
    auto map_w = [](void*, u64 p) -> const u16* {
      return reinterpret_cast<const u16*>((uintptr_t)p);
    };
    char buf[4096];
    trt_crt_va_reader rd{&fctx, true, next_u64, next_f64, map_c, map_w};
    i32 n = trt_crt_format_va(buf, sizeof(buf), fmt.c_str(), true, &rd);
    if (n < 0) n = 0;
    if (n >= (i32)sizeof(buf)) n = (i32)sizeof(buf) - 1;
    uint32_t tmp = x86_guest_alloc(ctx, (uint32_t)(n + 1) * 2, 1);
    if (tmp) {
      if (m.cs == 1) {
        memcpy(m.mem(tmp), buf, (size_t)n + 1);
      } else {
        for (int i = 0; i < n; ++i)
          x86_mem_write16(ctx, tmp + (uint32_t)i * 2,
                          (uint16_t)(unsigned char)buf[i]);
      }
      if (append)
        m.append_chars(obj, tmp, n);
      else
        m.set_chars(obj, tmp, n, m.cs);
      x86_guest_free(ctx, tmp);
    }
    *out = 0;
    return 1;
  }

  // Remaining string methods (MakeUpper/Trim/Delete/Insert/Replace/
  // Remove/AllocSysString/...): real on PE64, parked on PE32 with a
  // named log and a neutral return -- never a fabricated result.
  mfc32_log(ctx, symbol);
  *out = 0;
  return 1;
}

}  // namespace
