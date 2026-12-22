// tiramisu/src/trt/codepage.cpp (fonts-ime-locale cp)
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

// Latin-1 / Latin Extended-A precomposed letters <-> base + combining
// mark, for MB_PRECOMPOSED / MB_COMPOSITE / WC_COMPOSITECHECK /
// WC_SEPCHARS. Table: precomposed, base, mark.
struct compose_pair { u16 pre, base, mark; };
constexpr compose_pair k_compose[] = {
    {0x00C0,'A',0x0300},{0x00C1,'A',0x0301},{0x00C2,'A',0x0302},
    {0x00C3,'A',0x0303},{0x00C4,'A',0x0308},{0x00C5,'A',0x030A},
    {0x00C7,'C',0x0327},{0x00C8,'E',0x0300},{0x00C9,'E',0x0301},
    {0x00CA,'E',0x0302},{0x00CB,'E',0x0308},{0x00CC,'I',0x0300},
    {0x00CD,'I',0x0301},{0x00CE,'I',0x0302},{0x00CF,'I',0x0308},
    {0x00D1,'N',0x0303},{0x00D2,'O',0x0300},{0x00D3,'O',0x0301},
    {0x00D4,'O',0x0302},{0x00D5,'O',0x0303},{0x00D6,'O',0x0308},
    {0x00D9,'U',0x0300},{0x00DA,'U',0x0301},{0x00DB,'U',0x0302},
    {0x00DC,'U',0x0308},{0x00DD,'Y',0x0301},
    {0x00E0,'a',0x0300},{0x00E1,'a',0x0301},{0x00E2,'a',0x0302},
    {0x00E3,'a',0x0303},{0x00E4,'a',0x0308},{0x00E5,'a',0x030A},
    {0x00E7,'c',0x0327},{0x00E8,'e',0x0300},{0x00E9,'e',0x0301},
    {0x00EA,'e',0x0302},{0x00EB,'e',0x0308},{0x00EC,'i',0x0300},
    {0x00ED,'i',0x0301},{0x00EE,'i',0x0302},{0x00EF,'i',0x0308},
    {0x00F1,'n',0x0303},{0x00F2,'o',0x0300},{0x00F3,'o',0x0301},
    {0x00F4,'o',0x0302},{0x00F5,'o',0x0303},{0x00F6,'o',0x0308},
    {0x00F9,'u',0x0300},{0x00FA,'u',0x0301},{0x00FB,'u',0x0302},
    {0x00FC,'u',0x0308},{0x00FD,'y',0x0301},{0x00FF,'y',0x0308},
    {0x0100,'A',0x0304},{0x0101,'a',0x0304},{0x0102,'A',0x0306},
    {0x0103,'a',0x0306},{0x0104,'A',0x0328},{0x0105,'a',0x0328},
    {0x0106,'C',0x0301},{0x0107,'c',0x0301},{0x0108,'C',0x0302},
    {0x0109,'c',0x0302},{0x010A,'C',0x0307},{0x010B,'c',0x0307},
    {0x010C,'C',0x030C},{0x010D,'c',0x030C},{0x010E,'D',0x030C},
    {0x010F,'d',0x030C},{0x0112,'E',0x0304},{0x0113,'e',0x0304},
    {0x0114,'E',0x0306},{0x0115,'e',0x0306},{0x0116,'E',0x0307},
    {0x0117,'e',0x0307},{0x0118,'E',0x0328},{0x0119,'e',0x0328},
    {0x011A,'E',0x030C},{0x011B,'e',0x030C},{0x011C,'G',0x0302},
    {0x011D,'g',0x0302},{0x011E,'G',0x0306},{0x011F,'g',0x0306},
    {0x0120,'G',0x0307},{0x0121,'g',0x0307},{0x0122,'G',0x0327},
    {0x0123,'g',0x0327},{0x0124,'H',0x0302},{0x0125,'h',0x0302},
    {0x0128,'I',0x0303},{0x0129,'i',0x0303},{0x012A,'I',0x0304},
    {0x012B,'i',0x0304},{0x012C,'I',0x0306},{0x012D,'i',0x0306},
    {0x012E,'I',0x0328},{0x012F,'i',0x0328},{0x0130,'I',0x0307},
    {0x0134,'J',0x0302},{0x0135,'j',0x0302},{0x0136,'K',0x0327},
    {0x0137,'k',0x0327},{0x0139,'L',0x0301},{0x013A,'l',0x0301},
    {0x013B,'L',0x0327},{0x013C,'l',0x0327},{0x013D,'L',0x030C},
    {0x013E,'l',0x030C},{0x0143,'N',0x0301},{0x0144,'n',0x0301},
    {0x0145,'N',0x0327},{0x0146,'n',0x0327},{0x0147,'N',0x030C},
    {0x0148,'n',0x030C},{0x014C,'O',0x0304},{0x014D,'o',0x0304},
    {0x014E,'O',0x0306},{0x014F,'o',0x0306},{0x0150,'O',0x030B},
    {0x0151,'o',0x030B},{0x0154,'R',0x0301},{0x0155,'r',0x0301},
    {0x0156,'R',0x0327},{0x0157,'r',0x0327},{0x0158,'R',0x030C},
    {0x0159,'r',0x030C},{0x015A,'S',0x0301},{0x015B,'s',0x0301},
    {0x015C,'S',0x0302},{0x015D,'s',0x0302},{0x015E,'S',0x0327},
    {0x015F,'s',0x0327},{0x0160,'S',0x030C},{0x0161,'s',0x030C},
    {0x0162,'T',0x0327},{0x0163,'t',0x0327},{0x0164,'T',0x030C},
    {0x0165,'t',0x030C},{0x0168,'U',0x0303},{0x0169,'u',0x0303},
    {0x016A,'U',0x0304},{0x016B,'u',0x0304},{0x016C,'U',0x0306},
    {0x016D,'u',0x0306},{0x016E,'U',0x030A},{0x016F,'u',0x030A},
    {0x0170,'U',0x030B},{0x0171,'u',0x030B},{0x0172,'U',0x0328},
    {0x0173,'u',0x0328},{0x0174,'Y',0x0302},{0x0175,'y',0x0302},
    {0x0176,'Y',0x0308},{0x0177,'y',0x0308},{0x0178,'Y',0x0308},
    {0x0179,'Z',0x0301},{0x017A,'z',0x0301},{0x017B,'Z',0x0307},
    {0x017C,'z',0x0307},{0x017D,'Z',0x030C},{0x017E,'z',0x030C},
};
bool is_combining_mark(u16 c) { return c >= 0x0300 && c <= 0x036F; }
std::vector<u16> compose_wide(const std::vector<u16>& in) {
  std::vector<u16> out;
  for (size_t i = 0; i < in.size(); ++i) {
    if (i + 1 < in.size() && is_combining_mark(in[i + 1])) {
      bool done = false;
      for (const auto& e : k_compose)
        if (e.base == in[i] && e.mark == in[i + 1]) {
          out.push_back(e.pre);
          ++i;
          done = true;
          break;
        }
      if (done) continue;
    }
    out.push_back(in[i]);
  }
  return out;
}
std::vector<u16> decompose_wide(const std::vector<u16>& in) {
  std::vector<u16> out;
  for (u16 c : in) {
    bool done = false;
    for (const auto& e : k_compose)
      if (e.pre == c) {
        out.push_back(e.base);
        out.push_back(e.mark);
        done = true;
        break;
      }
    if (!done) out.push_back(c);
  }
  return out;
}

// UTF-16/32 codepages (1200/1201/12000/12001): byte-order-explicit
// transcoding, no table. 65000 (UTF-7) and 54936 (GB18030) stay
// named-fail in log_unsupported.
bool is_utf_codepage(u32 cp) {
  return cp == 1200 || cp == 1201 || cp == 12000 || cp == 12001;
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
  if (r != kCpUtf8 && !is_utf_codepage(r) && !find_table(r)) return 0;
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
  if (is_utf_codepage(r)) {
    out->max_char_size = (r == 1200 || r == 1201) ? 2 : 4;
    out->name = r == 1200 ? "1200 (UTF-16LE)"
                : r == 1201 ? "1201 (UTF-16BE)"
                : r == 12000 ? "12000 (UTF-32LE)"
                             : "12001 (UTF-32BE)";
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
  if (r == kCpUtf8 || is_utf_codepage(r)) {
    if (flags & ~kMbErrInvalid) return fail(kErrInvalidFlags);
  } else if (flags & ~0xFu) {  // PRECOMPOSED|COMPOSITE|USEGLYPH|ERR
    return fail(kErrInvalidFlags);
  }
  if ((flags & 0x1u) && (flags & 0x2u))  // PRECOMPOSED|COMPOSITE together
    return fail(kErrInvalidFlags);
  const int len = srclen < 0 ? (int)strlen(src) : srclen;
  if (is_utf_codepage(r)) {
    // srclen is BYTES here; -1 means NUL-terminated in the wide sense,
    // which strlen cannot measure -- treat the byte count as given.
    std::vector<u16> out;
    const bool be = (r == 1201 || r == 12001);
    const int unit = (r == 1200 || r == 1201) ? 2 : 4;
    if (len % unit) {
      if (err_invalid) return fail(kErrNoTranslation);
    }
    for (int i = 0; i + unit <= len; i += unit) {
      u32 c = 0;
      for (int k = 0; k < unit; ++k)
        c |= (u32)(u8)src[i + (be ? unit - 1 - k : k)] << (8 * k);
      if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
        if (unit == 2 && c >= 0xD800 && c <= 0xDBFF && i + 2 * unit <= len) {
          // surrogate pair in UTF-16: keep both units verbatim
          out.push_back((u16)c);
          continue;
        }
        if (unit == 2 && c >= 0xDC00 && c <= 0xDFFF && !out.empty() &&
            out.back() >= 0xD800 && out.back() <= 0xDBFF) {
          out.push_back((u16)c);
          continue;
        }
        if (err_invalid) return fail(kErrNoTranslation);
        out.push_back(0xFFFD);
        continue;
      }
      if (c > 0xFFFF) {
        const u32 v = c - 0x10000;
        out.push_back((u16)(0xD800 + (v >> 10)));
        out.push_back((u16)(0xDC00 + (v & 0x3FF)));
      } else {
        out.push_back((u16)c);
      }
    }
    if (srclen < 0 && (out.empty() || out.back() != 0)) out.push_back(0);
    const int need = (int)out.size();
    if (dstlen == 0) return need;
    if (dstlen < need) return fail(kErrInsufficient);
    memcpy(dst, out.data(), (size_t)need * sizeof(u16));
    return need;
  }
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
        // Consume the pair when the trail byte is in this codepage's
        // trail range (well-formed but unmapped), else just the lead
        // so the trail byte is re-read as its own character.
        bool trail_ok;
        if (r == 950)  // Big5: 0x40-0x7E, 0xA1-0xFE
          trail_ok = (trail >= 0x40 && trail <= 0x7E) ||
                     (trail >= 0xA1 && trail <= 0xFE);
        else if (r == 949)  // UHC: 0x41-0xFE except 0x7F
          trail_ok = trail >= 0x41 && trail <= 0xFE && trail != 0x7F;
        else  // 932/936: 0x40-0xFC/0xFE except 0x7F
          trail_ok = trail >= 0x40 && trail <= 0xFE && trail != 0x7F;
        i += trail_ok ? 2 : 1;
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
  // MB_COMPOSITE (2) decomposes; MB_PRECOMPOSED (1, the default when
  // neither is set) composes base+mark pairs. UTF-8 handled above by
  // flag rejection, matching Win32 (flags invalid for 65001).
  if (flags & 0x2u) out = decompose_wide(out);
  else if (r != kCpUtf8) out = compose_wide(out);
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
  if (r == kCpUtf8 || is_utf_codepage(r)) {
    if (flags & ~kWcErrInvalid) return fail(kErrInvalidFlags);
    // Win32 requires def/used NULL only for CP_UTF7/CP_UTF8; the
    // UTF-16/32 codepages accept them (used stays 0: no defaulting).
    if (r == kCpUtf8 && (def || used)) return fail(kErrInvalidParam);
  } else if (flags & ~(0x10u | 0x20u | 0x40u | kWcErrInvalid | 0x200u |
                       kWcNoBestFit)) {
    return fail(kErrInvalidFlags);
  }
  if (is_utf_codepage(r)) {
    int len = srclen;
    if (len < 0) { len = 0; while (src[len]) ++len; }
    std::vector<char> out;
    const bool be = (r == 1201 || r == 12001);
    const int unit = (r == 1200 || r == 1201) ? 2 : 4;
    for (int i = 0; i < len; ++i) {
      u32 c = src[i];
      if (unit == 4 && c >= 0xD800 && c <= 0xDBFF && i + 1 < len &&
          src[i + 1] >= 0xDC00 && src[i + 1] <= 0xDFFF) {
        c = 0x10000u + (((c - 0xD800) << 10) | (u32)(src[i + 1] - 0xDC00));
        ++i;
      } else if (c >= 0xD800 && c <= 0xDFFF && unit == 4) {
        if (err_invalid) return fail(kErrNoTranslation);
        c = 0xFFFD;
      }
      for (int k = 0; k < unit; ++k) {
        const int shift = be ? 8 * (unit - 1 - k) : 8 * k;
        out.push_back((char)((c >> shift) & 0xFF));
      }
    }
    if (srclen < 0)
      for (int k = 0; k < unit; ++k) out.push_back(0);
    const int need = (int)out.size();
    if (dstlen == 0) return need;
    if (dstlen < need) return fail(kErrInsufficient);
    memcpy(dst, out.data(), (size_t)need);
    return need;
  }
  int len = srclen;
  if (srclen < 0) {
    len = 0;
    while (src[len]) ++len;
  }
  const trt_cp_table* t = (r == kCpUtf8) ? nullptr : find_table(r);
  // WC_COMPOSITECHECK (0x200): compose base+mark before encoding.
  // WC_SEPCHARS (0x20): decompose precomposed, marks encode separately
  // (or default). WC_DISCARDNS (0x10): drop non-spacing marks instead
  // of defaulting them. Applied to a copy; srclen<0 NUL handled by len.
  std::vector<u16> src_copy;
  if (r != kCpUtf8 && (flags & (0x10u | 0x20u | 0x200u))) {
    int n = srclen;
    if (n < 0) { n = 0; while (src[n]) ++n; }
    src_copy.assign(src, src + n);
    if (flags & 0x200u) src_copy = compose_wide(src_copy);
    if (flags & 0x20u) src_copy = decompose_wide(src_copy);
    if (flags & 0x10u) {
      std::vector<u16> kept;
      for (u16 c : src_copy)
        if (!is_combining_mark(c)) kept.push_back(c);
      src_copy = kept;
    }
    src = src_copy.data();
    // len was computed from the original srclen above; recompute it and
    // keep the -1 NUL-termination contract via a trailing NUL unit.
    if (srclen < 0) src_copy.push_back(0);
    srclen = (int)src_copy.size();
    len = srclen;
    if (len == 0 || (len == 1 && src_copy[0] == 0)) {
      // Everything was discarded: zero bytes out (plus NUL if asked).
      if (dstlen == 0) return 1;
      if (dst && dstlen >= 1) dst[0] = 0;
      return 1;
    }
  }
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
