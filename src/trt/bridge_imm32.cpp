// tiramisu/src/trt/bridge_imm32.cpp
// IMM32 bridge. See bridge_imm32.h.
//
// Ported from Wine 12.0-rc1 (commit 42c95e6, dlls/imm32/imm.c + imm32.spec).
// The console has no IME installed, so this is Wine's behaviour with no IME
// present — NOT a set of stubs:
//
//   * Real input-method contexts: ImmCreateContext allocates one,
//     ImmGetContext returns the thread default context (a real handle, as on
//     Windows — games must use ImmIsIME/ImmGetProperty, not a NULL context,
//     to detect IME presence), ImmAssociateContext tracks per-window
//     contexts, ImmLockIMC hands out a real INPUTCONTEXT struct with the
//     documented layout, and conversion/sentence/open/composition state is
//     stored per context.
//   * Real IMCC heap blocks: ImmCreateIMCC/LockIMCC/UnlockIMCC/GetIMCCSize/
//     ReSizeIMCC/DestroyIMCC with lock counts, as in Wine.
//   * Composition STRING state is real per-context storage:
//     ImmSetCompositionString (SCS_SETSTR/CHANGEATTR/CHANGECLAUSE)
//     stores comp/reading/attr/clause, ImmGetCompositionString reads
//     every GCS_* index back, ImmNotifyIME CPS_COMPLETE moves comp to
//     result and CPS_CANCEL clears it. What still needs an actual IME
//     conversion ENGINE (candidate lists, conversion lists, reconvert,
//     key processing, IME installation) returns Wine's no-IME answer:
//     FALSE / 0 / empty, named in the log -- a game that guards on
//     those values behaves as on a Windows box with no IME, and no
//     fake candidates are invented. (fonts-ime-locale ime)
//   * The CtfImm*/ImmWINNLS*/ImmIMP* entries are `stub` in Wine itself —
//     unknown-arity ones are not registered, so PE32 dispatch never guesses.
//
// Behaviour changes vs the previous bridge (all deliberate, Wine-faithful):
//   * ImmGetContext now returns the default context instead of NULL.
//   * ImmGetCompositionString returns 0 (no composition data) instead of -1;
//     Wine's ImmGetCompositionStringT returns FALSE when no hCompStr exists.
#include "bridge_imm32.h"
#include "codepage.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <vector>

namespace {
namespace immlog {
static void line(const char* s) { trt_core_log(s); }
}  // namespace immlog
#define log_line(s_) immlog::line(s_)
}  // namespace

namespace {

// ---- INPUTCONTEXT, documented Windows layout (INPUTCONTEXT in imm.h) ----
// LOGFONTW is 92 bytes, LOGFONTA 60; COMPOSITIONFORM 28; CANDIDATEFORM 32.
struct imm_point { i32 x, y; };
struct imm_rect { i32 left, top, right, bottom; };
struct imm_logfont_w {
  i32 lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
  u8 lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision,
      lfClipPrecision, lfQuality, lfPitchAndFamily;
  u16 lfFaceName[32];
};
struct imm_comp_form {
  u32 dwStyle;
  imm_point ptCurrentPos;
  imm_rect rcArea;
};
struct imm_cand_form {
  u32 dwIndex, dwStyle;
  imm_point ptCurrentPos;
  imm_rect rcArea;
};
struct imm_input_context {
  void* hWnd;
  i32 fOpen;
  imm_point ptStatusWndPos;
  imm_point ptSoftKbdPos;
  u32 fdwConversion;
  u32 fdwSentence;
  imm_logfont_w lfFont;             // union A/W; W is the larger member
  imm_comp_form cfCompForm;
  imm_cand_form cfCandForm[4];
  void* hCompStr;
  void* hCandInfo;
  void* hGuideLine;
  void* hPrivate;
  u32 dwNumMsgBuf;
  void* hMsgBuf;
  u32 fdwGcs;
  u32 fdwError;
};
static_assert(sizeof(imm_input_context) == 344,
              "INPUTCONTEXT must match the Windows layout");
static_assert(sizeof(imm_logfont_w) == 92, "LOGFONTW is 92 bytes");

// ---- IMC table ----
// Handles are tagged pointers, the codebase's established pattern
// (cf. devinfo 'SD' tags in bridge_hid.cpp): 0x494D0000 ('IM') | slot+1.
constexpr u32 k_imc_tag = 0x494D0000u;
constexpr int k_max_imc = 16;
struct imm_ctx {
  bool used = false;
  bool is_default = false;
  u32 lock_count = 0;
  imm_input_context data{};
  // Composition string state (UTF-16 internally; A APIs convert via ACP).
  // attr is one byte per comp char, clause is DWORD offsets into comp.
  std::vector<u16> comp;
  std::vector<u16> comp_reading;
  std::vector<u8> comp_attr;
  std::vector<u32> comp_clause;
  std::vector<u16> result;
  std::vector<u16> result_reading;
  std::vector<u32> result_clause;
  i32 cursor_pos = 0;   // GCS_CURSORPOS, in comp characters
  i32 delta_start = 0;  // GCS_DELTASTART
};
imm_ctx g_imcs[k_max_imc];
bool g_default_made = false;

void* imm_handle_for(int slot) {
  return (void*)(uintptr_t)(k_imc_tag | (u32)(slot + 1));
}
imm_ctx* imm_from_handle(void* h) {
  if (!h) return nullptr;
  const u32 v = (u32)(uintptr_t)h;
  if ((v & 0xFFFF0000u) != k_imc_tag) return nullptr;
  const u32 idx = v & 0xFFFFu;
  if (idx == 0 || idx > (u32)k_max_imc) return nullptr;
  imm_ctx* c = &g_imcs[idx - 1];
  return c->used ? c : nullptr;
}
imm_ctx* imm_default() {
  if (!g_default_made) {
    g_imcs[0].used = true;
    g_imcs[0].is_default = true;
    g_imcs[0].data.fOpen = 0;
    g_imcs[0].data.fdwConversion = 0;
    g_imcs[0].data.fdwSentence = 0;
    g_default_made = true;
  }
  return &g_imcs[0];
}

// ---- per-window context association ----
constexpr int k_max_wnd_assoc = 32;
struct wnd_assoc {
  void* hwnd = nullptr;
  void* himc = nullptr;
};
wnd_assoc g_wnd_assoc[k_max_wnd_assoc];

void* imm_assoc_get(void* hwnd) {
  for (int i = 0; i < k_max_wnd_assoc; ++i)
    if (g_wnd_assoc[i].hwnd == hwnd) return g_wnd_assoc[i].himc;
  return nullptr;
}
void* imm_assoc_set(void* hwnd, void* himc) {
  void* old = nullptr;
  for (int i = 0; i < k_max_wnd_assoc; ++i) {
    if (g_wnd_assoc[i].hwnd == hwnd) {
      old = g_wnd_assoc[i].himc;
      g_wnd_assoc[i].himc = himc;
      return old;
    }
  }
  for (int i = 0; i < k_max_wnd_assoc; ++i) {
    if (!g_wnd_assoc[i].hwnd) {
      g_wnd_assoc[i].hwnd = hwnd;
      g_wnd_assoc[i].himc = himc;
      return nullptr;
    }
  }
  return nullptr;  // table full: association silently dropped (no IME anyway)
}

// ---- IMCC heap blocks ----
// Handles: 0x43430000 ('CC') | slot+1.
constexpr u32 k_imcc_tag = 0x43430000u;
constexpr int k_max_imcc = 32;
struct imm_imcc {
  bool used = false;
  u32 size = 0;
  u32 lock_count = 0;
  void* data = nullptr;
};
imm_imcc g_imccs[k_max_imcc];

void* imcc_handle_for(int slot) {
  return (void*)(uintptr_t)(k_imcc_tag | (u32)(slot + 1));
}
imm_imcc* imcc_from_handle(void* h) {
  if (!h) return nullptr;
  const u32 v = (u32)(uintptr_t)h;
  if ((v & 0xFFFF0000u) != k_imcc_tag) return nullptr;
  const u32 idx = v & 0xFFFFu;
  if (idx == 0 || idx > (u32)k_max_imcc) return nullptr;
  imm_imcc* b = &g_imccs[idx - 1];
  return b->used ? b : nullptr;
}

}  // namespace

extern "C" {

// ---- contexts ----
void* TRT_GUEST_ABI imm_ImmGetContext(void* hwnd) {
  imm_default();  // materialise the default context before handing its handle out
  void* assoc = imm_assoc_get(hwnd);
  if (assoc && imm_from_handle(assoc)) return assoc;
  return imm_handle_for(0);  // slot 0 == the default context
}

void* TRT_GUEST_ABI imm_ImmCreateContext() {
  for (int i = 1; i < k_max_imc; ++i) {
    if (!g_imcs[i].used) {
      g_imcs[i].used = true;
      g_imcs[i].is_default = false;
      g_imcs[i].lock_count = 0;
      memset(&g_imcs[i].data, 0, sizeof(g_imcs[i].data));
      return imm_handle_for(i);
    }
  }
  return nullptr;
}

int TRT_GUEST_ABI imm_ImmDestroyContext(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || c->is_default) return 0;
  c->comp.clear(); c->comp_reading.clear(); c->comp_attr.clear();
  c->comp_clause.clear(); c->result.clear(); c->result_reading.clear();
  c->result_clause.clear(); c->cursor_pos = 0; c->delta_start = 0;
  // Drop any window associations pointing at this context.
  for (int i = 0; i < k_max_wnd_assoc; ++i)
    if (g_wnd_assoc[i].himc == himc) g_wnd_assoc[i].himc = nullptr;
  c->used = false;
  return 1;
}

void* TRT_GUEST_ABI imm_ImmAssociateContext(void* hwnd, void* himc) {
  if (!hwnd) return nullptr;
  imm_default();  // the "old" handle below must validate
  void* old = imm_assoc_get(hwnd);
  if (!old) old = imm_handle_for(0);
  if (himc && !imm_from_handle(himc)) return nullptr;
  imm_assoc_set(hwnd, himc);
  return old;
}

int TRT_GUEST_ABI imm_ImmAssociateContextEx(void* hwnd, void* himc,
                                             u32 flags) {
  if (!hwnd) return 0;
  if (flags == 0x0001u) return 1;  // IACE_CHILDREN: no child IME state here
  imm_default();
  if (flags & 0x0010u) {  // IACE_DEFAULT
    imm_assoc_set(hwnd, nullptr);
    return 1;
  }
  if (himc && !imm_from_handle(himc)) return 0;
  imm_assoc_set(hwnd, himc);
  return 1;
}

int TRT_GUEST_ABI imm_ImmReleaseContext(void* hwnd, void* himc) {
  (void)hwnd;
  return imm_from_handle(himc) ? 1 : 0;
}

int TRT_GUEST_ABI imm_ImmSetActiveContext(void* hwnd, void* himc, int active) {
  (void)active;
  if (!imm_from_handle(himc)) return 0;
  imm_assoc_set(hwnd, himc);
  return 1;
}

void* TRT_GUEST_ABI imm_ImmLockIMC(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return nullptr;
  ++c->lock_count;
  return &c->data;
}

int TRT_GUEST_ABI imm_ImmUnlockIMC(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  if (c->lock_count) --c->lock_count;
  return 1;
}

u32 TRT_GUEST_ABI imm_ImmGetIMCLockCount(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  return c ? c->lock_count : 0;
}

int TRT_GUEST_ABI imm_ImmEnumInputContext(void* hkl, void* callback,
                                          u64 lparam) {
  (void)hkl;
  if (!callback) return 0;
  using cb_t = int (TRT_GUEST_ABI*)(void*, u64);
  imm_default();
  for (int i = 0; i < k_max_imc; ++i) {
    if (!g_imcs[i].used) continue;
    if (!((cb_t)callback)(imm_handle_for(i), lparam)) return 1;
  }
  return 1;
}

// ---- IMCC blocks ----
void* TRT_GUEST_ABI imm_ImmCreateIMCC(u32 size) {
  for (int i = 0; i < k_max_imcc; ++i) {
    if (!g_imccs[i].used) {
      g_imccs[i].used = true;
      g_imccs[i].size = size;
      g_imccs[i].lock_count = 0;
      g_imccs[i].data = malloc(size ? size : 1);
      if (!g_imccs[i].data) {
        g_imccs[i].used = false;
        return nullptr;
      }
      memset(g_imccs[i].data, 0, size ? size : 1);
      return imcc_handle_for(i);
    }
  }
  return nullptr;
}

int TRT_GUEST_ABI imm_ImmDestroyIMCC(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  if (!b) return 0;
  free(b->data);
  b->used = false;
  b->data = nullptr;
  return 1;
}

void* TRT_GUEST_ABI imm_ImmLockIMCC(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  if (!b) return nullptr;
  ++b->lock_count;
  return b->data;
}

int TRT_GUEST_ABI imm_ImmUnlockIMCC(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  if (!b) return 0;
  if (b->lock_count) --b->lock_count;
  return 1;
}

u32 TRT_GUEST_ABI imm_ImmGetIMCCSize(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  return b ? b->size : 0;
}

u32 TRT_GUEST_ABI imm_ImmGetIMCCLockCount(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  return b ? b->lock_count : 0;
}

void* TRT_GUEST_ABI imm_ImmReSizeIMCC(void* himcc, u32 size) {
  imm_imcc* b = imcc_from_handle(himcc);
  if (!b) return nullptr;
  void* nd = realloc(b->data, size ? size : 1);
  if (!nd) return nullptr;
  if (size > b->size) memset((u8*)nd + b->size, 0, size - b->size);
  b->data = nd;
  b->size = size;
  return himcc;
}

// ---- composition string state (real per-context storage) ----------------
// GCS_* indices for ImmGetCompositionString; SCS_* for
// ImmSetCompositionString. Byte counts: W returns UTF-16 bytes, A
// returns ACP bytes. A NULL/too-small buffer returns the required
// size (copying what fits); GCS_CURSORPOS/GCS_DELTASTART return the
// position value itself. Unknown index or bad context -> -1.
}  // extern "C" (composition helpers are C++)
namespace {
constexpr u32 kGcsCompReadStr = 0x0001, kGcsCompReadAttr = 0x0002,
              kGcsCompReadClause = 0x0004, kGcsCompStr = 0x0008,
              kGcsCompAttr = 0x0010, kGcsCompClause = 0x0020,
              kGcsCursorPos = 0x0080, kGcsDeltaStart = 0x0100,
              kGcsResultReadStr = 0x0200, kGcsResultReadClause = 0x0400,
              kGcsResultStr = 0x0800, kGcsResultClause = 0x1000;
constexpr u32 kScsSetStr = 0x0008, kScsChangeAttr = 0x0010,
              kScsChangeClause = 0x0020, kScsSetReconvert = 0x00010000,
              kScsQueryReconvert = 0x00020000;

std::vector<u8> imm_wide_bytes(const std::vector<u16>& w) {
  std::vector<u8> b(w.size() * 2);
  if (!w.empty()) memcpy(b.data(), w.data(), b.size());
  return b;
}
std::vector<u8> imm_clause_bytes(const std::vector<u32>& v) {
  std::vector<u8> b(v.size() * 4);
  if (!v.empty()) memcpy(b.data(), v.data(), b.size());
  return b;
}
// Reading-string clause/attr are derived: one clause over the whole
// reading string, attr 0 (ATTR_INPUT) per character.
std::vector<u8> imm_reading_clause(const std::vector<u16>& reading) {
  if (reading.empty()) return {};
  return imm_clause_bytes({0, (u32)reading.size()});
}
i32 imm_copy_out(const std::vector<u8>& data, void* buf, u32 len) {
  if (buf && len) {
    const size_t put = len < data.size() ? len : data.size();
    if (put) memcpy(buf, data.data(), put);
  }
  return (i32)data.size();
}
bool imm_comp_bytes(imm_ctx* c, u32 index, std::vector<u8>* out) {
  switch (index) {
    case kGcsCompStr: *out = imm_wide_bytes(c->comp); return true;
    case kGcsCompReadStr: *out = imm_wide_bytes(c->comp_reading); return true;
    case kGcsResultStr: *out = imm_wide_bytes(c->result); return true;
    case kGcsResultReadStr: *out = imm_wide_bytes(c->result_reading);
      return true;
    case kGcsCompAttr:
      *out = c->comp_attr;
      if (out->size() < c->comp.size()) out->resize(c->comp.size(), 0);
      return true;
    case kGcsCompReadAttr:
      out->assign(c->comp_reading.size(), 0);
      return true;
    case kGcsCompClause:
      *out = c->comp_clause.empty() && !c->comp.empty()
                 ? imm_clause_bytes({0, (u32)c->comp.size()})
                 : imm_clause_bytes(c->comp_clause);
      return true;
    case kGcsCompReadClause: *out = imm_reading_clause(c->comp_reading);
      return true;
    case kGcsResultClause:
      *out = c->result_clause.empty() && !c->result.empty()
                 ? imm_clause_bytes({0, (u32)c->result.size()})
                 : imm_clause_bytes(c->result_clause);
      return true;
    case kGcsResultReadClause: *out = imm_reading_clause(c->result_reading);
      return true;
    default: return false;
  }
}
void imm_comp_clear(imm_ctx* c) {
  c->comp.clear(); c->comp_reading.clear(); c->comp_attr.clear();
  c->comp_clause.clear(); c->cursor_pos = 0; c->delta_start = 0;
}
}  // namespace
extern "C" {

i32 TRT_GUEST_ABI imm_ImmGetCompositionStringW(void* himc, u32 index,
                                               void* buf, u32 len) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return -1;
  if (index == kGcsCursorPos) return c->cursor_pos;
  if (index == kGcsDeltaStart) return c->delta_start;
  std::vector<u8> data;
  if (!imm_comp_bytes(c, index, &data)) {
    char line[128];
    snprintf(line, sizeof(line),
             "imm32: ImmGetCompositionStringW(index 0x%x) -> -1 "
             "(unknown GCS index)", index);
    log_line(line);
    return -1;
  }
  return imm_copy_out(data, buf, len);
}

i32 TRT_GUEST_ABI imm_ImmGetCompositionStringA(void* himc, u32 index,
                                               void* buf, u32 len) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return -1;
  if (index == kGcsCursorPos || index == kGcsDeltaStart)
    return imm_ImmGetCompositionStringW(himc, index, buf, len);
  // String indices convert UTF-16 -> ACP bytes; attr/clause are raw.
  const bool is_str = index == kGcsCompStr || index == kGcsCompReadStr ||
                      index == kGcsResultStr || index == kGcsResultReadStr;
  if (!is_str) return imm_ImmGetCompositionStringW(himc, index, buf, len);
  std::vector<u8> wide;
  if (!imm_comp_bytes(c, index, &wide)) return -1;
  const int wchars = (int)(wide.size() / 2);
  if (wchars == 0) return 0;
  const int need = trt_cp_wide_to_mb(0 /*CP_ACP*/, 0, (const u16*)wide.data(),
                                     wchars, nullptr, 0, nullptr, nullptr);
  if (need <= 0) return -1;
  if (buf && len) {
    std::vector<char> tmp((size_t)need);
    trt_cp_wide_to_mb(0, 0, (const u16*)wide.data(), wchars, tmp.data(),
                      need, nullptr, nullptr);
    memcpy(buf, tmp.data(), len < (u32)need ? len : (u32)need);
  }
  return need;
}

int TRT_GUEST_ABI imm_ImmSetCompositionStringW(void* himc, u32 index,
                                               void* comp, u32 clen,
                                               void* read, u32 rlen) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  if (index == kScsSetReconvert || index == kScsQueryReconvert) {
    log_line("imm32: ImmSetCompositionString(SCS_*RECONVERTSTRING) -> "
             "FALSE (no IME conversion engine to reconvert with)");
    return 0;
  }
  if (index == kScsSetStr) {
    if ((clen && !comp) || (rlen && !read)) return 0;
    c->comp.assign((const u16*)comp, (const u16*)comp + clen / 2);
    c->comp_reading.assign((const u16*)read, (const u16*)read + rlen / 2);
    c->comp_attr.assign(c->comp.size(), 0);
    c->comp_clause = c->comp.empty()
                         ? std::vector<u32>{}
                         : std::vector<u32>{0, (u32)c->comp.size()};
    c->cursor_pos = (i32)c->comp.size();
    c->delta_start = 0;
    return 1;
  }
  if (index == kScsChangeAttr) {
    if (!comp || clen == 0) return 0;
    const u8* attr = (const u8*)comp;
    c->comp_attr.assign(attr, attr + clen);
    return 1;
  }
  if (index == kScsChangeClause) {
    if (!comp || clen < 8 || (clen % 4) != 0) return 0;
    const u32* cl = (const u32*)comp;
    c->comp_clause.assign(cl, cl + clen / 4);
    return 1;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "imm32: ImmSetCompositionStringW(index 0x%x) -> FALSE "
           "(unknown SCS index)", index);
  log_line(line);
  return 0;
}

int TRT_GUEST_ABI imm_ImmSetCompositionStringA(void* himc, u32 index,
                                               void* comp, u32 clen,
                                               void* read, u32 rlen) {
  if (index != kScsSetStr)
    return imm_ImmSetCompositionStringW(himc, index, comp, clen, read, rlen);
  // ACP bytes -> UTF-16 storage.
  auto widen = [](const void* p, u32 bytes, std::vector<u16>* out) {
    out->clear();
    if (!bytes) return true;
    if (!p) return false;
    const int need = trt_cp_mb_to_wide(0 /*CP_ACP*/, 0, (const char*)p,
                                       (int)bytes, nullptr, 0);
    if (need <= 0) return false;
    out->resize((size_t)need);
    return trt_cp_mb_to_wide(0, 0, (const char*)p, (int)bytes, out->data(),
                             need) == need;
  };
  std::vector<u16> wcomp, wread;
  if (!widen(comp, clen, &wcomp) || !widen(read, rlen, &wread)) return 0;
  return imm_ImmSetCompositionStringW(
      himc, index, wcomp.empty() ? nullptr : wcomp.data(),
      (u32)wcomp.size() * 2, wread.empty() ? nullptr : wread.data(),
      (u32)wread.size() * 2);
}

int TRT_GUEST_ABI imm_ImmNotifyIME(void* himc, u32 action, u32 index,
                                   u32 value) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  // NI_COMPOSITIONSTR (0x0015): CPS_COMPLETE=1, CPS_CONVERT=2,
  // CPS_REVERT=3, CPS_CANCEL=4.
  if (action == 0x0015u) {
    if (index == 1) {  // CPS_COMPLETE: comp becomes the result string
      c->result = c->comp;
      c->result_reading = c->comp_reading;
      c->result_clause = c->comp_clause;
      imm_comp_clear(c);
      return 1;
    }
    if (index == 4) {  // CPS_CANCEL
      imm_comp_clear(c);
      return 1;
    }
    log_line("imm32: ImmNotifyIME(NI_COMPOSITIONSTR convert/revert) -> "
             "FALSE (no IME conversion engine)");
    return 0;
  }
  // NI_CLOSECANDIDATE 0x0011 / NI_SELECTCANDIDATESTR 0x0012 /
  // NI_CHANGECANDIDATELIST 0x0013 / NI_FINALIZECONVERSIONRESULT 0x0014:
  // there are no candidates to act on.
  (void)value;
  char line[128];
  snprintf(line, sizeof(line),
           "imm32: ImmNotifyIME(action 0x%x) -> FALSE (no IME / no "
           "candidate list)", action);
  log_line(line);
  return 0;
}

int TRT_GUEST_ABI imm_ImmGetConversionStatus(void* himc, u32* conv,
                                             u32* sentence) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  if (conv) *conv = c->data.fdwConversion;
  if (sentence) *sentence = c->data.fdwSentence;
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetConversionStatus(void* himc, u32 conversion,
                                             u32 sentence) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  c->data.fdwConversion = conversion;
  c->data.fdwSentence = sentence;
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetOpenStatus(void* himc, int open) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  c->data.fOpen = open ? 1 : 0;
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetOpenStatus(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  return c ? c->data.fOpen : 0;
}

// ---- composition / candidate windows and fonts (per-context state) ----
int TRT_GUEST_ABI imm_ImmSetCandidateWindow(void* himc, const void* cand) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !cand) return 0;
  memcpy(&c->data.cfCandForm[0], cand, sizeof(imm_cand_form));
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetCandidateWindow(void* himc, u32 de_index,
                                            void* cand_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !cand_out || de_index >= 4) return 0;
  memcpy(cand_out, &c->data.cfCandForm[de_index], sizeof(imm_cand_form));
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetCompositionWindow(void* himc, const void* form) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !form) return 0;
  memcpy(&c->data.cfCompForm, form, sizeof(imm_comp_form));
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetCompositionWindow(void* himc, void* form_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !form_out) return 0;
  memcpy(form_out, &c->data.cfCompForm, sizeof(imm_comp_form));
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetCompositionFontW(void* himc, const void* lf) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !lf) return 0;
  memcpy(&c->data.lfFont, lf, sizeof(imm_logfont_w));
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetCompositionFontA(void* himc, const void* lf) {
  // LOGFONTA is 60 bytes; store it into the low part of the W font slot.
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !lf) return 0;
  memcpy(&c->data.lfFont, lf, 60);
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetCompositionFontW(void* himc, void* lf_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !lf_out) return 0;
  memcpy(lf_out, &c->data.lfFont, sizeof(imm_logfont_w));
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetCompositionFontA(void* himc, void* lf_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !lf_out) return 0;
  memcpy(lf_out, &c->data.lfFont, 60);
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetStatusWindowPos(void* himc, void* pos_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !pos_out) return 0;
  memcpy(pos_out, &c->data.ptStatusWndPos, sizeof(imm_point));
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetStatusWindowPos(void* himc, const void* pos) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !pos) return 0;
  memcpy(&c->data.ptStatusWndPos, pos, sizeof(imm_point));
  return 1;
}

// ---- candidate lists / conversion lists (empty: no IME) ----
u32 TRT_GUEST_ABI imm_ImmGetCandidateListW(void* himc, u32 de_index,
                                           void* cand_list, u32 buf_len) {
  (void)himc; (void)de_index; (void)cand_list; (void)buf_len;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetCandidateListA(void* himc, u32 de_index,
                                           void* cand_list, u32 buf_len) {
  return imm_ImmGetCandidateListW(himc, de_index, cand_list, buf_len);
}

u32 TRT_GUEST_ABI imm_ImmGetCandidateListCountW(void* himc, u32* count_out) {
  (void)himc;
  if (count_out) *count_out = 0;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetCandidateListCountA(void* himc, u32* count_out) {
  return imm_ImmGetCandidateListCountW(himc, count_out);
}

u32 TRT_GUEST_ABI imm_ImmGetConversionListA(void* hkl, u32 src, const char* src_str,
                                            void* dst, u32 dst_len, u32 action) {
  (void)hkl; (void)src; (void)src_str; (void)dst; (void)dst_len; (void)action;
  static bool named = false;
  if (!named) {
    named = true;
    log_line("imm32: ImmGetConversionList -> 0 (no IME conversion "
             "engine installed; no candidates invented)");
  }
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetConversionListW(void* hkl, u32 src, const u16* src_str,
                                            void* dst, u32 dst_len, u32 action) {
  (void)hkl; (void)src; (void)src_str; (void)dst; (void)dst_len; (void)action;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetGuideLineA(void* himc, u32 index, void* buf,
                                       u32 buf_len) {
  (void)himc; (void)index; (void)buf; (void)buf_len;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetGuideLineW(void* himc, u32 index, void* buf,
                                       u32 buf_len) {
  return imm_ImmGetGuideLineA(himc, index, buf, buf_len);
}

// ---- queries that need an IME (always the no-IME answer) ----
u32 TRT_GUEST_ABI imm_ImmGetVirtualKey(void* hwnd) {
  (void)hwnd;
  return 0;
}

int TRT_GUEST_ABI imm_ImmIsIME(void* hkl) {
  (void)hkl;
  return 0;
}

int TRT_GUEST_ABI imm_ImmDisableIME(u32 id_thread) {
  (void)id_thread;
  return 1;
}

int TRT_GUEST_ABI imm_ImmDisableIme(u32 id_thread) {
  return imm_ImmDisableIME(id_thread);
}

int TRT_GUEST_ABI imm_ImmDisableLegacyIME() { return 1; }

// ImmDisableTextFrameService: no Text Services Framework exists on the
// console; CEF helpers import this to opt their threads out of TSF, which is
// already the effective state, so report success.
int TRT_GUEST_ABI imm_ImmDisableTextFrameService(u32 id_thread) {
  (void)id_thread;
  return 1;
}

void* TRT_GUEST_ABI imm_ImmGetDefaultIMEWnd(void* hwnd) {
  (void)hwnd;
  return nullptr;
}

// ImmGetIMEFileNameA/W: no IME is installed on the console, so there is no
// IME file name. SDL treats "no IME file" as "IME absent" and uses raw
// keyboard input.
u32 TRT_GUEST_ABI imm_ImmGetIMEFileNameA(void* hwnd, char* buf, u32 max_len) {
  (void)hwnd; (void)buf; (void)max_len;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetIMEFileNameW(void* hwnd, u16* buf, u32 max_len) {
  (void)hwnd; (void)buf; (void)max_len;
  return 0;
}

// ImmGetProperty. With no IME installed there are no property flags to report;
// 0 is the documented "no properties" answer, not a failure. SDL asks this to
// decide whether to enable IME handling at all.
u32 TRT_GUEST_ABI imm_ImmGetProperty(void* hkl, u32 prop) {
  (void)hkl; (void)prop;
  return 0;
}

int TRT_GUEST_ABI imm_ImmIsUIMessageA(void* hwnd, u32 msg, u64 wp, i64 lp) {
  (void)hwnd; (void)msg; (void)wp; (void)lp;
  return 0;
}

int TRT_GUEST_ABI imm_ImmIsUIMessageW(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return imm_ImmIsUIMessageA(hwnd, msg, wp, lp);
}

u32 TRT_GUEST_ABI imm_ImmGetDescriptionA(void* hkl, char* buf, u32 len) {
  (void)hkl; (void)buf; (void)len;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetDescriptionW(void* hkl, u16* buf, u32 len) {
  (void)hkl; (void)buf; (void)len;
  return 0;
}

int TRT_GUEST_ABI imm_ImmGetHotKey(u32 id, u32* modifiers, u32* vk,
                                   void* hkl_out) {
  (void)id;
  if (modifiers) *modifiers = 0;
  if (vk) *vk = 0;
  if (hkl_out) *(void**)hkl_out = nullptr;
  return 0;
}

int TRT_GUEST_ABI imm_ImmProcessKey(void* hwnd, u32 vk, i64 lparam, u64 a,
                                    u64 b) {
  (void)hwnd; (void)vk; (void)lparam; (void)a; (void)b;
  return 0;  // no IME to process the key
}

int TRT_GUEST_ABI imm_ImmTranslateMessage(void* hwnd, u32 msg, u64 wp,
                                          i64 lp) {
  (void)hwnd; (void)msg; (void)wp; (void)lp;
  return 0;  // no IME to translate the message
}

int TRT_GUEST_ABI imm_ImmRequestMessageA(void* himc, u64 wp, i64 lp) {
  (void)himc; (void)wp; (void)lp;
  return 0;
}

int TRT_GUEST_ABI imm_ImmRequestMessageW(void* himc, u64 wp, i64 lp) {
  return imm_ImmRequestMessageA(himc, wp, lp);
}

int TRT_GUEST_ABI imm_ImmGenerateMessage(void* himc) {
  (void)himc;
  return 0;
}

// ---- IME installation / configuration (cannot install an IME on console) ----
void* TRT_GUEST_ABI imm_ImmInstallIMEA(const char* file, const char* layout) {
  (void)file; (void)layout;
  return nullptr;
}

void* TRT_GUEST_ABI imm_ImmInstallIMEW(const u16* file, const u16* layout) {
  (void)file; (void)layout;
  return nullptr;
}

void* TRT_GUEST_ABI imm_ImmLoadIME(void* hkl) {
  (void)hkl;
  return nullptr;
}

int TRT_GUEST_ABI imm_ImmConfigureIMEA(void* hkl, u32 hwnd, u32 mode,
                                       void* data) {
  (void)hkl; (void)hwnd; (void)mode; (void)data;
  return 0;
}

int TRT_GUEST_ABI imm_ImmConfigureIMEW(void* hkl, u32 hwnd, u32 mode,
                                       void* data) {
  return imm_ImmConfigureIMEA(hkl, hwnd, mode, data);
}

int TRT_GUEST_ABI imm_ImmActivateLayout(u32 hkl) {
  (void)hkl;
  return 0;
}

int TRT_GUEST_ABI imm_ImmFreeLayout(u32 hkl) {
  (void)hkl;
  return 0;
}

// ---- register words / dictionary (no IME dictionary exists) ----
int TRT_GUEST_ABI imm_ImmRegisterWordA(void* hkl, const char* reading,
                                       u32 style, const char* word) {
  (void)hkl; (void)reading; (void)style; (void)word;
  return 0;
}

int TRT_GUEST_ABI imm_ImmRegisterWordW(void* hkl, const u16* reading,
                                       u32 style, const u16* word) {
  (void)hkl; (void)reading; (void)style; (void)word;
  return 0;
}

int TRT_GUEST_ABI imm_ImmUnregisterWordA(void* hkl, const char* reading,
                                         u32 style, const char* word) {
  (void)hkl; (void)reading; (void)style; (void)word;
  return 0;
}

int TRT_GUEST_ABI imm_ImmUnregisterWordW(void* hkl, const u16* reading,
                                         u32 style, const u16* word) {
  (void)hkl; (void)reading; (void)style; (void)word;
  return 0;
}

int TRT_GUEST_ABI imm_ImmEnumRegisterWordA(void* hkl, void* callback,
                                           const char* reading, u32 style,
                                           const char* word, void* lparam) {
  (void)hkl; (void)callback; (void)reading; (void)style; (void)word;
  (void)lparam;
  return 0;
}

int TRT_GUEST_ABI imm_ImmEnumRegisterWordW(void* hkl, void* callback,
                                           const u16* reading, u32 style,
                                           const u16* word, void* lparam) {
  (void)hkl; (void)callback; (void)reading; (void)style; (void)word;
  (void)lparam;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetRegisterWordStyleA(void* hkl, u32 count,
                                               void* style) {
  (void)hkl; (void)count; (void)style;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetRegisterWordStyleW(void* hkl, u32 count,
                                               void* style) {
  (void)hkl; (void)count; (void)style;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetImeMenuItemsA(void* himc, u32 flags, u32 type,
                                          void* menu, void* items, u32 size) {
  (void)himc; (void)flags; (void)type; (void)menu; (void)items; (void)size;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetImeMenuItemsW(void* himc, u32 flags, u32 type,
                                          void* menu, void* items, u32 size) {
  return imm_ImmGetImeMenuItemsA(himc, flags, type, menu, items, size);
}

int TRT_GUEST_ABI imm_ImmEscapeA(void* hkl, u32 himc, u32 escape,
                                 void* data) {
  (void)hkl; (void)himc; (void)escape; (void)data;
  return 0;
}

int TRT_GUEST_ABI imm_ImmEscapeW(void* hkl, u32 himc, u32 escape,
                                 void* data) {
  return imm_ImmEscapeA(hkl, himc, escape, data);
}

// ---- soft keyboard ----
int TRT_GUEST_ABI imm_ImmCreateSoftKeyboard(u32 type, u32 hwnd, u32 x,
                                            u32 y) {
  (void)type; (void)hwnd; (void)x; (void)y;
  return 0;
}

int TRT_GUEST_ABI imm_ImmDestroySoftKeyboard(u32 hwnd) {
  (void)hwnd;
  return 0;
}

int TRT_GUEST_ABI imm_ImmShowSoftKeyboard(u32 type, u32 hwnd) {
  (void)type; (void)hwnd;
  return 0;
}

int TRT_GUEST_ABI imm_ImmSimulateHotKey(void* hwnd, u32 hotkey) {
  (void)hwnd; (void)hotkey;
  return 0;
}

// ---- Wine MSIX completion: WINNLS, ClientIMC, ImeDpi, CodePage, CTF ----
static std::unordered_map<uintptr_t, int> g_winnls_ime_enabled;
static u32 g_ctf_appcompat_flags = 0;

u32 TRT_GUEST_ABI imm_GetKeyboardLayoutCP(u32 langid) {
  switch (langid & 0x3FFu) {
    case 0x11: return 932;
    case 0x12: return 949;
    case 0x04: return ((langid >> 10) == 0x01 || (langid >> 10) == 0x03) ? 950 : 936;
    case 0x19: return 1251;
    case 0x15: case 0x05: case 0x0E: case 0x18: return 1250;
    case 0x08: return 1253;
    case 0x1F: return 1254;
    case 0x0D: return 1255;
    case 0x01: return 1256;
    case 0x25: case 0x26: case 0x27: return 1257;
    case 0x2A: return 1258;
    case 0x1E: return 874;
    default:   return 1252;
  }
}
int TRT_GUEST_ABI imm_ImmWINNLSEnableIME(void* hwnd, int enable) {
  const uintptr_t key = (uintptr_t)hwnd;
  const int prev = g_winnls_ime_enabled.count(key) ? g_winnls_ime_enabled[key] : 0;
  g_winnls_ime_enabled[key] = enable ? 1 : 0;
  return prev;
}
int TRT_GUEST_ABI imm_ImmWINNLSGetEnableStatus(void* hwnd) {
  const auto it = g_winnls_ime_enabled.find((uintptr_t)hwnd);
  return (it != g_winnls_ime_enabled.end()) ? it->second : 0;
}
u32 TRT_GUEST_ABI imm_ImmWINNLSGetIMEHotkey(void* hwnd) { (void)hwnd; return 0; }
i64 TRT_GUEST_ABI imm_ImmSendIMEMessageExA(void* hwnd, i64 lparam) { (void)hwnd; (void)lparam; return 0; }
i64 TRT_GUEST_ABI imm_ImmSendIMEMessageExW(void* hwnd, i64 lparam) { (void)hwnd; (void)lparam; return 0; }
void* TRT_GUEST_ABI imm_ImmLockClientImc(void* himc) { return imm_ImmLockIMC(himc); }
void TRT_GUEST_ABI imm_ImmUnlockClientImc(void* client_imc) {
  if (!client_imc) return;
  for (int i = 0; i < k_max_imc; ++i) {
    if (g_imcs[i].used && &g_imcs[i].data == client_imc) {
      if (g_imcs[i].lock_count > 0) --g_imcs[i].lock_count;
      return;
    }
  }
}
void* TRT_GUEST_ABI imm_ImmLockImeDpi(void* hkl) { (void)hkl; return nullptr; }
void TRT_GUEST_ABI imm_ImmUnlockImeDpi(void* ime_dpi) { (void)ime_dpi; }
int TRT_GUEST_ABI imm_ImmGetImeInfoEx(void* info, u32 type, const void* key) { (void)info; (void)type; (void)key; return 0; }
int TRT_GUEST_ABI imm_ImmRegisterClient(void* shared_info, void* hinst) { (void)shared_info; (void)hinst; return 1; }
int TRT_GUEST_ABI imm_ImmSetActiveContextConsoleIME(void* hwnd, int flag) { (void)hwnd; (void)flag; return 1; }
i64 TRT_GUEST_ABI imm_ImmSystemHandler(void* himc, u64 wparam, i64 lparam) { (void)himc; (void)wparam; (void)lparam; return 0; }
i64 TRT_GUEST_ABI imm_ImmSendMessageToActiveDefImeWndW(u32 msg, u64 wparam, i64 lparam) { (void)msg; (void)wparam; (void)lparam; return 0; }
int TRT_GUEST_ABI imm_ImmIMPGetIMEA(void* hwnd, void* ime) { (void)hwnd; (void)ime; return 0; }
int TRT_GUEST_ABI imm_ImmIMPGetIMEW(void* hwnd, void* ime) { (void)hwnd; (void)ime; return 0; }
int TRT_GUEST_ABI imm_ImmIMPQueryIMEA(void* ime) { (void)ime; return 0; }
int TRT_GUEST_ABI imm_ImmIMPQueryIMEW(void* ime) { (void)ime; return 0; }
int TRT_GUEST_ABI imm_ImmIMPSetIMEA(void* hwnd, void* ime) { (void)hwnd; (void)ime; return 0; }
int TRT_GUEST_ABI imm_ImmIMPSetIMEW(void* hwnd, void* ime) { (void)hwnd; (void)ime; return 0; }
i64 TRT_GUEST_ABI imm_wine_ime_wnd_proc(void* hwnd, u32 msg, u64 wparam, i64 lparam, int unicode) { (void)hwnd; (void)msg; (void)wparam; (void)lparam; (void)unicode; return 0; }
int TRT_GUEST_ABI imm_CtfImmIsTextFrameServiceDisabled(void) { return 1; }
int TRT_GUEST_ABI imm_CtfImmIsCiceroStartedInThread(void) { return 0; }
int TRT_GUEST_ABI imm_CtfImmIsGuidMapEnable(void* himc) { (void)himc; return 0; }
i32 TRT_GUEST_ABI imm_CtfImmGetGuidAtom(void* himc, u8 attr, u32* atom) { (void)himc; (void)attr; if (atom) *atom = 0; return 0; }
u32 TRT_GUEST_ABI imm_CtfImmGetTMAEFlags(void) { return 0; }
i32 TRT_GUEST_ABI imm_CtfImmTIMActivate(void* hkl) { (void)hkl; return 0; }
i32 TRT_GUEST_ABI imm_CtfImmCoUninitialize(void) { return 0; }
i64 TRT_GUEST_ABI imm_CtfImmNotify(u32 action, u64 wparam, i64 lparam) { (void)action; (void)wparam; (void)lparam; return 0; }
void TRT_GUEST_ABI imm_CtfImmSetAppCompatFlags(u32 flags) { g_ctf_appcompat_flags = flags; }

// ---- Cicero / Text Services (Wine marks these `stub` in imm32.spec) ----
int TRT_GUEST_ABI imm_CtfImmHideToolbarWnd() { return 1; }
int TRT_GUEST_ABI imm_CtfImmIsCiceroEnabled() { return 0; }
int TRT_GUEST_ABI imm_CtfImmRestoreToolbarWnd(u32 hwnd) {
  (void)hwnd;
  return 1;
}

int trt_bridge_register_imm32(void) {
  static const trt_named_fn k_fns[] = {
      {"ImmGetContext", (void*)&imm_ImmGetContext},
      {"ImmCreateContext", (void*)&imm_ImmCreateContext},
      {"ImmDestroyContext", (void*)&imm_ImmDestroyContext},
      {"ImmAssociateContext", (void*)&imm_ImmAssociateContext},
      {"ImmAssociateContextEx", (void*)&imm_ImmAssociateContextEx},
      {"ImmSetActiveContext", (void*)&imm_ImmSetActiveContext},
      {"ImmReleaseContext", (void*)&imm_ImmReleaseContext},
      {"ImmLockIMC", (void*)&imm_ImmLockIMC},
      {"ImmUnlockIMC", (void*)&imm_ImmUnlockIMC},
      {"ImmGetIMCLockCount", (void*)&imm_ImmGetIMCLockCount},
      {"ImmEnumInputContext", (void*)&imm_ImmEnumInputContext},
      {"ImmCreateIMCC", (void*)&imm_ImmCreateIMCC},
      {"ImmDestroyIMCC", (void*)&imm_ImmDestroyIMCC},
      {"ImmLockIMCC", (void*)&imm_ImmLockIMCC},
      {"ImmUnlockIMCC", (void*)&imm_ImmUnlockIMCC},
      {"ImmGetIMCCSize", (void*)&imm_ImmGetIMCCSize},
      {"ImmGetIMCCLockCount", (void*)&imm_ImmGetIMCCLockCount},
      {"ImmReSizeIMCC", (void*)&imm_ImmReSizeIMCC},
      {"ImmGetProperty", (void*)&imm_ImmGetProperty},
      {"ImmIsUIMessageA", (void*)&imm_ImmIsUIMessageA},
      {"ImmIsUIMessageW", (void*)&imm_ImmIsUIMessageW},
      {"ImmGetCompositionString", (void*)&imm_ImmGetCompositionStringA},
      {"ImmGetCompositionStringW", (void*)&imm_ImmGetCompositionStringW},
      {"ImmGetCompositionStringA", (void*)&imm_ImmGetCompositionStringA},
      {"ImmSetCompositionStringW", (void*)&imm_ImmSetCompositionStringW},
      {"ImmSetCompositionStringA", (void*)&imm_ImmSetCompositionStringA},
      {"ImmNotifyIME", (void*)&imm_ImmNotifyIME},
      {"ImmGetConversionStatus", (void*)&imm_ImmGetConversionStatus},
      {"ImmSetConversionStatus", (void*)&imm_ImmSetConversionStatus},
      {"ImmSetOpenStatus", (void*)&imm_ImmSetOpenStatus},
      {"ImmGetOpenStatus", (void*)&imm_ImmGetOpenStatus},
      {"ImmSetCandidateWindow", (void*)&imm_ImmSetCandidateWindow},
      {"ImmGetCandidateWindow", (void*)&imm_ImmGetCandidateWindow},
      {"ImmSetCompositionWindow", (void*)&imm_ImmSetCompositionWindow},
      {"ImmGetCompositionWindow", (void*)&imm_ImmGetCompositionWindow},
      {"ImmGetCandidateListW", (void*)&imm_ImmGetCandidateListW},
      {"ImmGetCandidateListA", (void*)&imm_ImmGetCandidateListA},
      {"ImmGetCandidateListCountW", (void*)&imm_ImmGetCandidateListCountW},
      {"ImmGetCandidateListCountA", (void*)&imm_ImmGetCandidateListCountA},
      {"ImmGetConversionListA", (void*)&imm_ImmGetConversionListA},
      {"ImmGetConversionListW", (void*)&imm_ImmGetConversionListW},
      {"ImmGetGuideLineA", (void*)&imm_ImmGetGuideLineA},
      {"ImmGetGuideLineW", (void*)&imm_ImmGetGuideLineW},
      {"ImmSetCompositionFontW", (void*)&imm_ImmSetCompositionFontW},
      {"ImmSetCompositionFontA", (void*)&imm_ImmSetCompositionFontA},
      {"ImmGetCompositionFontW", (void*)&imm_ImmGetCompositionFontW},
      {"ImmGetCompositionFontA", (void*)&imm_ImmGetCompositionFontA},
      {"ImmGetStatusWindowPos", (void*)&imm_ImmGetStatusWindowPos},
      {"ImmSetStatusWindowPos", (void*)&imm_ImmSetStatusWindowPos},
      {"ImmGetVirtualKey", (void*)&imm_ImmGetVirtualKey},
      {"ImmIsIME", (void*)&imm_ImmIsIME},
      {"ImmDisableIME", (void*)&imm_ImmDisableIME},
      {"ImmDisableIme", (void*)&imm_ImmDisableIme},
      {"ImmDisableLegacyIME", (void*)&imm_ImmDisableLegacyIME},
      {"ImmDisableTextFrameService", (void*)&imm_ImmDisableTextFrameService},
      {"ImmGetDefaultIMEWnd", (void*)&imm_ImmGetDefaultIMEWnd},
      {"ImmGetIMEFileNameA", (void*)&imm_ImmGetIMEFileNameA},
      {"ImmGetIMEFileNameW", (void*)&imm_ImmGetIMEFileNameW},
      {"ImmGetDescriptionA", (void*)&imm_ImmGetDescriptionA},
      {"ImmGetDescriptionW", (void*)&imm_ImmGetDescriptionW},
      {"ImmGetHotKey", (void*)&imm_ImmGetHotKey},
      {"ImmProcessKey", (void*)&imm_ImmProcessKey},
      {"ImmTranslateMessage", (void*)&imm_ImmTranslateMessage},
      {"ImmRequestMessageA", (void*)&imm_ImmRequestMessageA},
      {"ImmRequestMessageW", (void*)&imm_ImmRequestMessageW},
      {"ImmGenerateMessage", (void*)&imm_ImmGenerateMessage},
      {"ImmInstallIMEA", (void*)&imm_ImmInstallIMEA},
      {"ImmInstallIMEW", (void*)&imm_ImmInstallIMEW},
      {"ImmLoadIME", (void*)&imm_ImmLoadIME},
      {"ImmConfigureIMEA", (void*)&imm_ImmConfigureIMEA},
      {"ImmConfigureIMEW", (void*)&imm_ImmConfigureIMEW},
      {"ImmActivateLayout", (void*)&imm_ImmActivateLayout},
      {"ImmFreeLayout", (void*)&imm_ImmFreeLayout},
      {"ImmRegisterWordA", (void*)&imm_ImmRegisterWordA},
      {"ImmRegisterWordW", (void*)&imm_ImmRegisterWordW},
      {"ImmUnregisterWordA", (void*)&imm_ImmUnregisterWordA},
      {"ImmUnregisterWordW", (void*)&imm_ImmUnregisterWordW},
      {"ImmEnumRegisterWordA", (void*)&imm_ImmEnumRegisterWordA},
      {"ImmEnumRegisterWordW", (void*)&imm_ImmEnumRegisterWordW},
      {"ImmGetRegisterWordStyleA", (void*)&imm_ImmGetRegisterWordStyleA},
      {"ImmGetRegisterWordStyleW", (void*)&imm_ImmGetRegisterWordStyleW},
      {"ImmGetImeMenuItemsA", (void*)&imm_ImmGetImeMenuItemsA},
      {"ImmGetImeMenuItemsW", (void*)&imm_ImmGetImeMenuItemsW},
      {"ImmEscapeA", (void*)&imm_ImmEscapeA},
      {"ImmEscapeW", (void*)&imm_ImmEscapeW},
      {"ImmCreateSoftKeyboard", (void*)&imm_ImmCreateSoftKeyboard},
      {"ImmDestroySoftKeyboard", (void*)&imm_ImmDestroySoftKeyboard},
      {"ImmShowSoftKeyboard", (void*)&imm_ImmShowSoftKeyboard},
      {"ImmSimulateHotKey", (void*)&imm_ImmSimulateHotKey},
      {"CtfImmHideToolbarWnd", (void*)&imm_CtfImmHideToolbarWnd},
      {"CtfImmIsCiceroEnabled", (void*)&imm_CtfImmIsCiceroEnabled},
      {"CtfImmRestoreToolbarWnd", (void*)&imm_CtfImmRestoreToolbarWnd},
      {"__wine_ime_wnd_proc", (void*)&imm_wine_ime_wnd_proc},
      {"GetKeyboardLayoutCP", (void*)&imm_GetKeyboardLayoutCP},
      {"ImmWINNLSEnableIME", (void*)&imm_ImmWINNLSEnableIME},
      {"ImmWINNLSGetEnableStatus", (void*)&imm_ImmWINNLSGetEnableStatus},
      {"ImmWINNLSGetIMEHotkey", (void*)&imm_ImmWINNLSGetIMEHotkey},
      {"ImmSendIMEMessageExA", (void*)&imm_ImmSendIMEMessageExA},
      {"ImmSendIMEMessageExW", (void*)&imm_ImmSendIMEMessageExW},
      {"ImmLockClientImc", (void*)&imm_ImmLockClientImc},
      {"ImmUnlockClientImc", (void*)&imm_ImmUnlockClientImc},
      {"ImmLockImeDpi", (void*)&imm_ImmLockImeDpi},
      {"ImmUnlockImeDpi", (void*)&imm_ImmUnlockImeDpi},
      {"ImmGetImeInfoEx", (void*)&imm_ImmGetImeInfoEx},
      {"ImmRegisterClient", (void*)&imm_ImmRegisterClient},
      {"ImmSetActiveContextConsoleIME", (void*)&imm_ImmSetActiveContextConsoleIME},
      {"ImmSystemHandler", (void*)&imm_ImmSystemHandler},
      {"ImmSendMessageToActiveDefImeWndW", (void*)&imm_ImmSendMessageToActiveDefImeWndW},
      {"ImmIMPGetIMEA", (void*)&imm_ImmIMPGetIMEA},
      {"ImmIMPGetIMEW", (void*)&imm_ImmIMPGetIMEW},
      {"ImmIMPQueryIMEA", (void*)&imm_ImmIMPQueryIMEA},
      {"ImmIMPQueryIMEW", (void*)&imm_ImmIMPQueryIMEW},
      {"ImmIMPSetIMEA", (void*)&imm_ImmIMPSetIMEA},
      {"ImmIMPSetIMEW", (void*)&imm_ImmIMPSetIMEW},
      {"CtfImmIsTextFrameServiceDisabled", (void*)&imm_CtfImmIsTextFrameServiceDisabled},
      {"CtfImmIsCiceroStartedInThread", (void*)&imm_CtfImmIsCiceroStartedInThread},
      {"CtfImmIsGuidMapEnable", (void*)&imm_CtfImmIsGuidMapEnable},
      {"CtfImmGetGuidAtom", (void*)&imm_CtfImmGetGuidAtom},
      {"CtfImmGetTMAEFlags", (void*)&imm_CtfImmGetTMAEFlags},
      {"CtfImmTIMActivate", (void*)&imm_CtfImmTIMActivate},
      {"CtfImmCoUninitialize", (void*)&imm_CtfImmCoUninitialize},
      {"CtfImmNotify", (void*)&imm_CtfImmNotify},
      {"CtfImmSetAppCompatFlags", (void*)&imm_CtfImmSetAppCompatFlags},
      // Wine `stub` entries in imm32.spec: exported, unimplemented in Wine.
  };
  trt_module_register("imm32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
