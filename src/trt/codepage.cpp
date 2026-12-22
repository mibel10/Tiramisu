// tiramisu/src/trt/codepage.cpp
// See codepage.h. Tables: codepage_tables.inc (tools/gen_codepage_tables.py).
#include "codepage.h"
#include "thunk.h"

#include <atomic>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <unordered_map>
#include <vector>

extern "C" void TRT_STDCALL trt_SetLastError(u32 error);

namespace {

constexpr u32 kCpUtf8 = 65001;
constexpr u32 kErrInvalidParam = 87;
constexpr u32 kErrInsufficient = 122;
constexpr u32 kErrInvalidFlags = 1004;
constexpr u32 kErrNoTranslation = 1113;
constexpr u32 kMbErrInvalid = 0x8;        // MB_ERR_INVALID_CHARS
constexpr u32 kWcErrInvalid = 0x80;       // WC_ERR_INVALID_CHARS
constexpr u32 kWcNoBestFit = 0x400;       // WC_NO_BEST_FIT_CHARS

std::atomic<u32> g_active_acp{1252};

struct trt_cp_table {
  u32 cp;
  u32 max_char;
  const char* name;
  const u16* single;  // bytes 0x80..0xFF, 0xFFFF = undefined
  const u32* pairs;   // packed (code<<16)|unicode, sorted by code
  u32 pair_count;
  u8 lead[12];
};

#include "codepage_tables.inc"

static_assert(sizeof(k_cp_tables) / sizeof(k_cp_tables[0]) <= 64,
              "encode-map slots");

const trt_cp_table* find_table(u32 cp) {
  for (const auto& t : k_cp_tables)
    if (t.cp == cp) return &t;
  return nullptr;
}

bool is_oem_graphics_cp(u32 cp) {
  switch (cp) {
    case 437: case 720: case 737: case 775: case 850: case 852:
    case 855: case 857: case 858: case 860: case 861: case 862:
    case 863: case 864: case 865: case 866: case 869:
      return true;
    default:
      return false;
  }
}

// IBM graphics for OEM control bytes 0x01..0x1F (Windows maps these in
// OEMCP conversion; tab/LF/CR stay themselves so text survives).
u16 oem_graphics(u8 b) {
  static const u16 k_gfx[31] = {
      0x263A, 0x263B, 0x2665, 0x2666, 0x2663, 0x2660, 0x2022, 0x25D8,
      0x25CB, 0x25D9, 0x2642, 0x2640, 0x266A, 0x266B, 0x263C, 0x25BA,
      0x25C4, 0x2195, 0x203C, 0x00B6, 0x00A7, 0x25AC, 0x21A8, 0x2191,
      0x2193, 0x2192, 0x2190, 0x221F, 0x2194, 0x25B2, 0x25BC,
  };
  return (b >= 1 && b <= 31) ? k_gfx[b - 1] : 0;
}

bool lead_in(const trt_cp_table& t, u8 b) {
  for (int i = 0; i + 1 < 12 && t.lead[i]; i += 2)
    if (b >= t.lead[i] && b <= t.lead[i + 1]) return true;
  return false;
}

// Binary search the packed DBCS pair table. Returns unicode or 0xFFFF.
u16 pair_lookup(const trt_cp_table& t, u16 code) {
  u32 lo = 0, hi = t.pair_count;
  while (lo < hi) {
    const u32 mid = lo + (hi - lo) / 2;
    const u16 c = (u16)(t.pairs[mid] >> 16);
    if (c < code) lo = mid + 1;
    else if (c > code) hi = mid;
    else return (u16)(t.pairs[mid] & 0xFFFF);
  }
  return 0xFFFF;
}

void log_unsupported(u32 cp) {
  static std::mutex mu;
  static u32 seen[16];
  static int n_seen = 0;
  std::lock_guard<std::mutex> g(mu);
  for (int i = 0; i < n_seen; ++i)
    if (seen[i] == cp) return;
  if (n_seen < 16) seen[n_seen++] = cp;
  char line[128];
  snprintf(line, sizeof(line),
           "codepage: conversion for CP%u not implemented, failing honestly "
           "(was silently CP1252)", cp);
  trt_core_log(line);
}

// Reverse (unicode -> bytes) map per table, built once. Insertion order is
// the canonical-choice rule: ASCII, then single bytes, then DBCS pairs in
// ascending code order; first writer wins for duplicate unicode values.
constexpr int kMaxTables = 64;
std::unordered_map<u16, u16> g_encode[kMaxTables];
std::once_flag g_encode_once[kMaxTables];

const std::unordered_map<u16, u16>& encode_map(const trt_cp_table& t) {
  const int idx = (int)(&t - k_cp_tables);
  std::call_once(g_encode_once[idx], [&] {
    auto& m = g_encode[idx];
    m.reserve(t.pair_count + 256);
    for (u32 b = 0; b < 0x80; ++b) m.emplace((u16)b, (u16)b);
    for (u32 b = 0x80; b < 0x100; ++b) {
      const u16 u = t.single[b - 0x80];
      if (u != 0xFFFF && !lead_in(t, (u8)b)) m.emplace(u, (u16)b);
    }
    for (u32 i = 0; i < t.pair_count; ++i)
      m.emplace((u16)(t.pairs[i] & 0xFFFF), (u16)(t.pairs[i] >> 16));
    if (is_oem_graphics_cp(t.cp)) {
      for (u8 b = 1; b <= 31; ++b) m.emplace(oem_graphics(b), (u16)b);
      m.emplace((u16)0x2302, (u16)0x7F);
    }
  });
  return g_encode[idx];
}

// Best-fit mappings Windows applies unless WC_NO_BEST_FIT_CHARS. Only the
// well-known CP932 set; other codepages have no extras beyond exact maps.
u16 best_fit(u32 cp, u16 u) {
  if (cp != 932) return 0;
  switch (u) {
    case 0xFF5E: return 0x8160;  // fullwidth tilde -> wave dash bytes
    case 0x2225: return 0x8161;  // parallel to -> double vertical line
    case 0xFF0D: return 0x817C;  // fullwidth hyphen-minus -> minus sign
    case 0xFFE0: return 0x8191;  // fullwidth cent
    case 0xFFE1: return 0x8192;  // fullwidth pound
    case 0xFFE2: return 0x81CA;  // fullwidth not sign
    case 0x00A5: return 0x005C;  // yen sign -> backslash byte
    case 0x203E: return 0x007E;  // overline -> tilde byte
    case 0xFF3C: return 0x005C;  // fullwidth backslash
    default: return 0;
  }
}

// Strict UTF-8 decode of one sequence. Returns bytes consumed (>0) and the
// codepoint, or 0 when the sequence is invalid/truncated.
int utf8_decode_strict(const char* s, int avail, u32* cp_out) {
  const u8 c = (u8)s[0];
  if (c < 0x80) { *cp_out = c; return 1; }
  int need = 0;
  u32 cp = 0;
  if ((c & 0xE0) == 0xC0) { need = 2; cp = c & 0x1F; }
  else if ((c & 0xF0) == 0xE0) { need = 3; cp = c & 0x0F; }
  else if ((c & 0xF8) == 0xF0) { need = 4; cp = c & 0x07; }
  else return 0;
  if (avail < need) return 0;
  for (int k = 1; k < need; ++k) {
    const u8 cc = (u8)s[k];
    if ((cc & 0xC0) != 0x80) return 0;
    cp = (cp << 6) | (cc & 0x3F);
  }
  if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) ||
      (need == 4 && cp < 0x10000) || cp > 0x10FFFF ||
      (cp >= 0xD800 && cp <= 0xDFFF))
    return 0;
  *cp_out = cp;
  return need;
}

int fail(u32 err) {
  trt_SetLastError(err);
  return 0;
}

}  // namespace

extern "C" {

u32 trt_cp_active_acp(void) { return g_active_acp.load(); }

int trt_cp_set_active_acp(u32 cp) {
  if (cp != kCpUtf8 && !find_table(cp)) return 0;
  g_active_acp.store(cp);
  char line[96];
  snprintf(line, sizeof(line), "codepage: active ANSI codepage -> %u", cp);
  trt_core_log(line);
  return 1;
}

void trt_cp_reset(void) { g_active_acp.store(1252); }

int trt_cp_resolve(u32 cp, u32* resolved) {
  u32 r = cp;
  if (cp == 0 || cp == 3) r = g_active_acp.load();  // CP_ACP / CP_THREAD_ACP
  else if (cp == 1) r = 437;                        // CP_OEMCP
  else if (cp == 2) r = 10000;                      // CP_MACCP
  if (r != kCpUtf8 && !find_table(r)) return 0;
  if (resolved) *resolved = r;
  return 1;
}

int trt_cp_is_implemented(u32 cp) { return trt_cp_resolve(cp, nullptr); }

int trt_cp_is_valid_windows(u32 cp) {
  if (trt_cp_resolve(cp, nullptr)) return 1;
  // The broad Windows list (.161: UCRT validates the locale ANSI codepage
  // in _create_locale — "Japanese" is 932 — and rejecting a listed CP
  // surfaces as runtime_error("bad locale name")). Listing a CP here does
  // NOT claim conversion: unimplemented ones fail conversion/GetCPInfo.
  static const u32 kCps[] = {
      37, 42, 500, 708, 1026, 1047, 1140, 1141, 1142, 1143, 1144, 1145,
      1146, 1147, 1148, 1149, 1200, 1201, 12000, 12001, 1361, 10001, 10002,
      10003, 10004, 10005, 10006, 10007, 10008, 10010, 10017, 10029, 10079,
      10081, 10082, 20105, 20106, 20107, 20108, 20261, 20269, 20273, 20277,
      20278, 20280, 20284, 20285, 20290, 20297, 20420, 20423, 20424, 20833,
      20838, 20871, 20880, 20905, 20924, 20932, 20936, 20949, 21025, 21027,
      28601, 28602, 29001, 50220, 50221, 50222, 50225, 50226, 50227, 50229,
      50930, 50931, 50932, 50935, 50936, 50937, 50939, 51932, 51936, 51949,
      51950, 52936, 54936, 57002, 57003, 57004, 57005, 57006, 57007, 57008,
      57009, 57010, 57011, 65000,
  };
  for (u32 c : kCps)
    if (c == cp) return 1;
  return 0;
}

int trt_cp_lead_byte(u32 cp, u8 ch) {
  u32 r = 0;
  if (!trt_cp_resolve(cp, &r) || r == kCpUtf8) return 0;
  const trt_cp_table* t = find_table(r);
  return (t && t->max_char == 2 && lead_in(*t, ch)) ? 1 : 0;
}

int trt_cp_get_info(u32 cp, trt_cp_info_out* out) {
  if (!out) return 0;
  u32 r = 0;
  if (!trt_cp_resolve(cp, &r)) return 0;
  memset(out, 0, sizeof(*out));
  out->codepage = r;
  out->default_char[0] = '?';
  out->unicode_default_char = 0xFFFD;
  if (r == kCpUtf8) {
    out->max_char_size = 4;
    out->name = "65001 (UTF-8)";
    return 1;
  }
  const trt_cp_table* t = find_table(r);
  out->max_char_size = t->max_char;
  memcpy(out->lead_byte, t->lead, sizeof(out->lead_byte));
  out->name = t->name;
  if (r == 932) out->unicode_default_char = 0x30FB;  // Windows CP932 default
  return 1;
}

int trt_cp_parse_active_codepage(const char* text, u32* out) {
  if (!text || !out) return 0;
  while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
    ++text;
  char buf[32];
  size_t n = 0;
  while (text[n] && n + 1 < sizeof(buf)) {
    char c = text[n];
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    buf[n++] = c;
  }
  while (n && (buf[n - 1] == ' ' || buf[n - 1] == '\t' ||
               buf[n - 1] == '\r' || buf[n - 1] == '\n'))
    --n;
  buf[n] = 0;
  if (!strcmp(buf, "utf-8") || !strcmp(buf, "utf8")) {
    *out = kCpUtf8;
    return 1;
  }
  if (!n) return 0;
  u32 v = 0;
  for (size_t i = 0; i < n; ++i) {
    if (buf[i] < '0' || buf[i] > '9') return 0;
    v = v * 10 + (u32)(buf[i] - '0');
    if (v > 99999) return 0;
  }
  if (v != kCpUtf8 && !find_table(v)) return 0;
  *out = v;
  return 1;
}

int trt_cp_mb_to_wide(u32 cp, u32 flags, const char* src, int srclen,
                      u16* dst, int dstlen) {
  if (!src || srclen == 0 || srclen < -1 || dstlen < 0 ||
      (!dst && dstlen > 0))
    return fail(kErrInvalidParam);
  u32 r = 0;
  if (!trt_cp_resolve(cp, &r)) {
    log_unsupported(cp);
    return fail(kErrInvalidParam);
  }
  const bool err_invalid = (flags & kMbErrInvalid) != 0;
  if (r == kCpUtf8) {
    if (flags & ~kMbErrInvalid) return fail(kErrInvalidFlags);
  } else if (flags & ~0xFu) {  // PRECOMPOSED|COMPOSITE|USEGLYPH|ERR
    return fail(kErrInvalidFlags);
  }
  const int len = srclen < 0 ? (int)strlen(src) : srclen;
  std::vector<u16> out;
  out.reserve((size_t)len + 1);
  const trt_cp_table* t = (r == kCpUtf8) ? nullptr : find_table(r);
  for (int i = 0; i < len;) {
    const u8 b = (u8)src[i];
    if (r == kCpUtf8) {
      u32 c = 0;
      const int used = utf8_decode_strict(src + i, len - i, &c);
      if (!used) {
        if (err_invalid) return fail(kErrNoTranslation);
        out.push_back(0xFFFD);
        ++i;
        continue;
      }
      if (c > 0xFFFF) {
        const u32 v = c - 0x10000;
        out.push_back((u16)(0xD800 + (v >> 10)));
        out.push_back((u16)(0xDC00 + (v & 0x3FF)));
      } else {
        out.push_back((u16)c);
      }
      i += used;
      continue;
    }
    if (t->max_char == 2 && lead_in(*t, b)) {
      if (i + 1 >= len) {  // truncated lead byte
        if (err_invalid) return fail(kErrNoTranslation);
        out.push_back(0xFFFD);
        ++i;
        continue;
      }
      const u8 trail = (u8)src[i + 1];
      const u16 u = pair_lookup(*t, (u16)((b << 8) | trail));
      if (u == 0xFFFF) {
        if (err_invalid) return fail(kErrNoTranslation);
        out.push_back(0xFFFD);
        // Consume the pair when the trail byte is in trail range (the
        // sequence was well-formed but unmapped), else just the lead.
        i += (trail >= 0x40 && trail != 0x7F && trail != 0xFF) ? 2 : 1;
        continue;
      }
      out.push_back(u);
      i += 2;
      continue;
    }
    if (b < 0x80) {
      if (is_oem_graphics_cp(r) && b >= 1 && b <= 31 &&
          b != '\t' && b != '\n' && b != '\r')
        out.push_back(oem_graphics(b));
      else if (is_oem_graphics_cp(r) && b == 0x7F)
        out.push_back(0x2302);
      else
        out.push_back(b);
      ++i;
      continue;
    }
    const u16 u = t->single[b - 0x80];
    if (u == 0xFFFF) {  // undefined byte in this codepage
      if (err_invalid) return fail(kErrNoTranslation);
      // Windows maps undefined SBCS bytes to the C1/control codepoint of
      // the same value (the old CP1252 behaviour, now per-codepage);
      // US-ASCII has no such fallback and gets U+FFFD.
      out.push_back(r == 20127 ? (u16)0xFFFD : (u16)b);
    } else {
      out.push_back(u);
    }
    ++i;
  }
  if (srclen < 0) out.push_back(0);
  const int need = (int)out.size();
  if (dstlen == 0) return need;
  if (dstlen < need) return fail(kErrInsufficient);
  memcpy(dst, out.data(), (size_t)need * sizeof(u16));
  return need;
}

int trt_cp_wide_to_mb(u32 cp, u32 flags, const u16* src, int srclen,
                      char* dst, int dstlen, const char* def, void* used) {
  if (used) *(int*)used = 0;
  if (!src || srclen == 0 || srclen < -1 || dstlen < 0 ||
      (!dst && dstlen > 0))
    return fail(kErrInvalidParam);
  u32 r = 0;
  if (!trt_cp_resolve(cp, &r)) {
    log_unsupported(cp);
    return fail(kErrInvalidParam);
  }
  const bool err_invalid = (flags & kWcErrInvalid) != 0;
  if (r == kCpUtf8) {
    if (flags & ~kWcErrInvalid) return fail(kErrInvalidFlags);
    if (def || used) return fail(kErrInvalidParam);  // per Win32 docs
  } else if (flags & ~(0x10u | 0x20u | 0x40u | kWcErrInvalid | 0x200u |
                       kWcNoBestFit)) {
    return fail(kErrInvalidFlags);
  }
  int len = srclen;
  if (srclen < 0) {
    len = 0;
    while (src[len]) ++len;
  }
  const trt_cp_table* t = (r == kCpUtf8) ? nullptr : find_table(r);
  // Default character bytes (DBCS defaults may be two bytes).
  u8 def_bytes[2] = {(u8)'?', 0};
  int def_len = 1;
  if (def && def[0]) {
    def_bytes[0] = (u8)def[0];
    if (t && t->max_char == 2 && lead_in(*t, (u8)def[0]) && def[1]) {
      def_bytes[1] = (u8)def[1];
      def_len = 2;
    }
  }
  std::vector<char> out;
  out.reserve((size_t)len + 1);
  bool used_default = false;
  for (int i = 0; i < len; ++i) {
    const u16 c = src[i];
    u32 cpoint = c;
    bool paired = false;
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len &&
        src[i + 1] >= 0xDC00 && src[i + 1] <= 0xDFFF) {
      cpoint = 0x10000u + (((u32)(c - 0xD800) << 10) | (u32)(src[i + 1] - 0xDC00));
      paired = true;
    } else if (c >= 0xD800 && c <= 0xDFFF) {
      if (err_invalid) return fail(kErrNoTranslation);
      cpoint = 0xFFFD;  // unpaired surrogate -> replacement (not CESU-8)
    }
    if (r == kCpUtf8) {
      if (cpoint < 0x80) {
        out.push_back((char)cpoint);
      } else if (cpoint < 0x800) {
        out.push_back((char)(0xC0 | (cpoint >> 6)));
        out.push_back((char)(0x80 | (cpoint & 0x3F)));
      } else if (cpoint < 0x10000) {
        out.push_back((char)(0xE0 | (cpoint >> 12)));
        out.push_back((char)(0x80 | ((cpoint >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cpoint & 0x3F)));
      } else {
        out.push_back((char)(0xF0 | (cpoint >> 18)));
        out.push_back((char)(0x80 | ((cpoint >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cpoint >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cpoint & 0x3F)));
      }
      if (paired) ++i;
      continue;
    }
    u16 code = 0;
    bool found = false;
    if (cpoint <= 0xFFFF) {
      const auto& m = encode_map(*t);
      auto it = m.find((u16)cpoint);
      if (it != m.end()) {
        code = it->second;
        found = true;
      } else if (!(flags & kWcNoBestFit)) {
        code = best_fit(r, (u16)cpoint);
        found = code != 0;
      }
    }
    if (!found) {
      used_default = true;
      for (int k = 0; k < def_len; ++k) out.push_back((char)def_bytes[k]);
    } else if (code > 0xFF) {
      out.push_back((char)(code >> 8));
      out.push_back((char)(code & 0xFF));
    } else {
      out.push_back((char)code);
    }
    if (paired) ++i;
  }
  if (srclen < 0) out.push_back(0);
  if (used) *(int*)used = used_default ? 1 : 0;
  const int need = (int)out.size();
  if (dstlen == 0) return need;
  if (dstlen < need) return fail(kErrInsufficient);
  memcpy(dst, out.data(), (size_t)need);
  return need;
}

}  // extern "C"
