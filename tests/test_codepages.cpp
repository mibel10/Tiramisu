// tiramisu/tests/test_codepages.cpp
// Real codepage conversion (media audit 2026-12-22 fix 2): DBCS
// 932/936/949/950 + single-byte tables, MB/WC_ERR_INVALID_CHARS,
// GetCPInfo/GetCPInfoEx honesty, activeCodePage manifest -> GetACP.
// Before this every codepage silently decoded as CP1252.
#include "../src/trt/codepage.h"

#include <stdio.h>
#include <string.h>

extern "C" {
int TRT_STDCALL trt_MultiByteToWideChar(u32, u32, const char*, int, u16*, int);
int TRT_STDCALL trt_WideCharToMultiByte(u32, u32, const u16*, int, char*, int,
                                        const char*, void*);
u32 TRT_STDCALL trt_GetACP(void);
int TRT_STDCALL trt_GetCPInfo(u32, void*);
int TRT_STDCALL trt_GetCPInfoExW(u32, u32, void*);
int TRT_STDCALL trt_GetCPInfoExA(u32, u32, void*);
int TRT_STDCALL trt_IsValidCodePage(u32);
int TRT_STDCALL trt_IsDBCSLeadByte(u8);
int TRT_STDCALL trt_IsDBCSLeadByteEx(u32, u8);
u32 TRT_STDCALL trt_GetLastError(void);
void TRT_STDCALL trt_SetLastError(u32);
int TRT_STDCALL trt_GetLocaleInfoW(u32, u32, u16*, int);
int TRT_STDCALL trt_GetLocaleInfoA(u32, u32, char*, int);
int TRT_STDCALL trt_GetLocaleInfoEx(const u16*, u32, u16*, int);
int TRT_STDCALL trt_LCMapStringW(u32, u32, const u16*, int, u16*, int);
int TRT_STDCALL trt_LCMapStringA(u32, u32, const char*, int, char*, int);
int TRT_STDCALL trt_CompareStringW(u32, u32, const u16*, int, const u16*, int);
int TRT_STDCALL trt_SetThreadLocale(u32);
u32 TRT_STDCALL trt_GetThreadLocale(void);
}

static int g_fail = 0;
#define CHECK(cond, msg)                                       \
  do {                                                         \
    if (!(cond)) {                                             \
      printf("FAIL %s:%d %s\n", __FILE__, __LINE__, msg);      \
      ++g_fail;                                                \
    }                                                          \
  } while (0)

static bool mb_eq(u32 cp, const char* bytes, int blen, const u16* want,
                  int wlen) {
  u16 buf[64];
  int n = trt_MultiByteToWideChar(cp, 0, bytes, blen, buf, 64);
  return n == wlen && memcmp(buf, want, (size_t)wlen * 2) == 0;
}
static bool wc_eq(u32 cp, const u16* wide, int wlen, const char* want,
                  int blen) {
  char buf[64];
  int used = -1;
  int n = trt_WideCharToMultiByte(cp, 0, wide, wlen, buf, 64, nullptr, &used);
  return n == blen && used == 0 && memcmp(buf, want, (size_t)blen) == 0;
}

int main() {
  trt_cp_reset();

  // ---- DBCS round-trips (the mojibake cases) ----
  {
    const char sjis[] = "\x82\xa0\x82\xa2\x82\xa4\x93\xfa\x96\x7b";  // aiueo? a i u + nihon
    const u16 want[] = {0x3042, 0x3044, 0x3046, 0x65E5, 0x672C};
    CHECK(mb_eq(932, sjis, 10, want, 5), "932 Shift-JIS decode");
    CHECK(wc_eq(932, want, 5, sjis, 10), "932 Shift-JIS encode");
    const char half[] = "\xb6";  // halfwidth kana
    const u16 half_w[] = {0xFF76};
    CHECK(mb_eq(932, half, 1, half_w, 1), "932 halfwidth kana");
    const char wave[] = "\x81\x60";
    const u16 wave_w[] = {0x301C};  // MS table: wave dash, not U+FF5E
    CHECK(mb_eq(932, wave, 2, wave_w, 1), "932 wave dash MS mapping");
    const u16 full_tilde[] = {0xFF5E};
    CHECK(wc_eq(932, full_tilde, 1, wave, 2), "932 best-fit fullwidth tilde");
    char buf[8]; int used = 0;
    int n = trt_WideCharToMultiByte(932, 0x400 /*WC_NO_BEST_FIT_CHARS*/,
                                    full_tilde, 1, buf, 8, nullptr, &used);
    CHECK(n == 1 && buf[0] == '?' && used == 1, "932 NO_BEST_FIT -> default");
  }
  {
    const char gbk[] = "\xd6\xd0\xce\xc4";  // zhongwen
    const u16 want[] = {0x4E2D, 0x6587};
    CHECK(mb_eq(936, gbk, 4, want, 2), "936 GBK decode");
    CHECK(wc_eq(936, want, 2, gbk, 4), "936 GBK encode");
    const char euro[] = "\x80";
    const u16 euro_w[] = {0x20AC};
    CHECK(mb_eq(936, euro, 1, euro_w, 1), "936 0x80 euro");
    CHECK(wc_eq(936, euro_w, 1, euro, 1), "936 euro encode");
  }
  {
    const char uhc[] = "\xc7\xd1\xb1\xb9";  // hanguk
    const u16 want[] = {0xD55C, 0xAD6D};
    CHECK(mb_eq(949, uhc, 4, want, 2), "949 UHC decode");
    CHECK(wc_eq(949, want, 2, uhc, 4), "949 UHC encode");
  }
  {
    const char big5[] = "\xa4\xa4\xa4\xe5";  // zhongwen (traditional)
    const u16 want[] = {0x4E2D, 0x6587};
    CHECK(mb_eq(950, big5, 4, want, 2), "950 Big5 decode");
    CHECK(wc_eq(950, want, 2, big5, 4), "950 Big5 encode");
  }

  // ---- single-byte round-trips ----
  struct Sb { u32 cp; char b; u16 u; };
  const Sb sbs[] = {
      {1250, (char)0x9C, 0x015B}, {1251, (char)0xC0, 0x0410},
      {1251, (char)0xDF, 0x042F}, {1252, (char)0x80, 0x20AC},
      {1253, (char)0xC0, 0x0390}, {1255, (char)0xE0, 0x05D0},
      {1256, (char)0xC7, 0x0627}, {1257, (char)0xE0, 0x0105},
      {1258, (char)0xE0, 0x00E0}, {874, (char)0xA1, 0x0E01},
      {437, (char)0x81, 0x00FC},  {850, (char)0x81, 0x00FC},
      {866, (char)0x80, 0x0410},  {28591, (char)0xE9, 0x00E9},
      {28591, (char)0x80, 0x0080}, {20866, (char)0xE0, 0x042E}  // KOI8-R 0xE0 is capital Yu; small yu is 0xC0,
  };
  for (const Sb& s : sbs) {
    CHECK(mb_eq(s.cp, &s.b, 1, &s.u, 1), "SBCS decode");
    CHECK(wc_eq(s.cp, &s.u, 1, &s.b, 1), "SBCS encode");
  }
  {  // OEM graphics + text controls
    const char face[] = "\x01";
    const u16 face_w[] = {0x263A};
    CHECK(mb_eq(437, face, 1, face_w, 1), "437 0x01 graphics");
    CHECK(wc_eq(437, face_w, 1, face, 1), "437 graphics encode");
    const char nl[] = "\n";
    const u16 nl_w[] = {0x000A};
    CHECK(mb_eq(437, nl, 1, nl_w, 1), "437 LF stays LF");
  }

  // ---- invalid-char flags ----
  {
    u16 buf[16];
    trt_SetLastError(0);
    CHECK(trt_MultiByteToWideChar(932, 8, "\x82", 1, buf, 16) == 0 &&
              trt_GetLastError() == 1113,
          "MB_ERR_INVALID_CHARS truncated DBCS fails 1113");
    CHECK(trt_MultiByteToWideChar(932, 0, "\x82", 1, buf, 16) == 1 &&
              buf[0] == 0xFFFD,
          "truncated DBCS -> U+FFFD without flag");
    trt_SetLastError(0);
    CHECK(trt_MultiByteToWideChar(65001, 8, "\xc3\x28", 2, buf, 16) == 0 &&
              trt_GetLastError() == 1113,
          "MB_ERR_INVALID_CHARS bad UTF-8 fails");
    int n = trt_MultiByteToWideChar(65001, 0, "\xc3\x28", 2, buf, 16);
    CHECK(n == 2 && buf[0] == 0xFFFD && buf[1] == '(',
          "bad UTF-8 -> U+FFFD without flag");
    trt_SetLastError(0);
    CHECK(trt_MultiByteToWideChar(1252, 8, "\x81", 1, buf, 16) == 0 &&
              trt_GetLastError() == 1113,
          "MB_ERR_INVALID_CHARS undefined SBCS byte fails");
    CHECK(trt_MultiByteToWideChar(1252, 0, "\x81", 1, buf, 16) == 1 &&
              buf[0] == 0x0081,
          "undefined SBCS byte -> C1 without flag");
    char cbuf[16];
    const u16 lone[] = {0xD800};
    trt_SetLastError(0);
    CHECK(trt_WideCharToMultiByte(65001, 0x80, lone, 1, cbuf, 16, nullptr,
                                  nullptr) == 0 &&
              trt_GetLastError() == 1113,
          "WC_ERR_INVALID_CHARS unpaired surrogate fails");
    n = trt_WideCharToMultiByte(65001, 0, lone, 1, cbuf, 16, nullptr, nullptr);
    CHECK(n == 3 && (u8)cbuf[0] == 0xEF && (u8)cbuf[1] == 0xBF &&
              (u8)cbuf[2] == 0xBD,
          "unpaired surrogate -> U+FFFD UTF-8 (not CESU)");
    trt_SetLastError(0);
    const u16 a[] = {'A'};
    CHECK(trt_WideCharToMultiByte(65001, 0, a, 1, cbuf, 16, "?", nullptr) == 0 &&
              trt_GetLastError() == 87,
          "UTF-8 with default char -> ERROR_INVALID_PARAMETER");
  }

  // ---- default char / used flag ----
  {
    char buf[16];
    int used = 0;
    const u16 zhong[] = {0x4E2D};
    int n = trt_WideCharToMultiByte(1252, 0, zhong, 1, buf, 16, nullptr, &used);
    CHECK(n == 1 && buf[0] == '?' && used == 1, "unmappable -> ? + used");
    n = trt_WideCharToMultiByte(1252, 0, zhong, 1, buf, 16, "#", &used);
    CHECK(n == 1 && buf[0] == '#' && used == 1, "custom default char");
    const u16 emoji[] = {0xD83D, 0xDE00};
    n = trt_WideCharToMultiByte(932, 0, emoji, 2, buf, 16, "\x81\x40", &used);
    CHECK(n == 2 && (u8)buf[0] == 0x81 && (u8)buf[1] == 0x40 && used == 1,
          "DBCS two-byte default char");
  }

  // ---- size query / insufficient buffer / unsupported honesty ----
  {
    u16 buf[4];
    CHECK(trt_MultiByteToWideChar(932, 0, "\x82\xa0\x82\xa2", 4, nullptr, 0) == 2,
          "size query decodes DBCS");
    trt_SetLastError(0);
    CHECK(trt_MultiByteToWideChar(932, 0, "\x82\xa0\x82\xa2", 4, buf, 1) == 0 &&
              trt_GetLastError() == 122,
          "too-small dst -> ERROR_INSUFFICIENT_BUFFER");
    trt_SetLastError(0);
    CHECK(trt_MultiByteToWideChar(50220, 0, "abc", 3, buf, 4) == 0 &&
              trt_GetLastError() == 87,
          "unimplemented CP fails, not CP1252");
    CHECK(trt_IsValidCodePage(50220) == 1, "IsValidCodePage broad list kept");
    CHECK(trt_IsValidCodePage(9999) == 0, "IsValidCodePage rejects unknown");
    CHECK(trt_IsValidCodePage(932) == 1 && trt_IsValidCodePage(1251) == 1,
          "IsValidCodePage implemented");
  }

  // ---- GetCPInfo / GetCPInfoEx honesty ----
  {
    struct { u32 max; u8 def[2]; u8 lead[12]; u16 pad; } ci;
    memset(&ci, 0xAA, sizeof(ci));
    CHECK(trt_GetCPInfo(932, &ci) == 1 && ci.max == 2 && ci.def[0] == '?' &&
              ci.lead[0] == 0x81 && ci.lead[1] == 0x9F && ci.lead[2] == 0xE0 &&
              ci.lead[3] == 0xFC && ci.lead[4] == 0,
          "GetCPInfo 932 DBCS + default char");
    CHECK(trt_GetCPInfo(1252, &ci) == 1 && ci.max == 1 && ci.lead[0] == 0,
          "GetCPInfo 1252 SBCS");
    CHECK(trt_GetCPInfo(65001, &ci) == 1 && ci.max == 4, "GetCPInfo UTF-8");
    trt_SetLastError(0);
    CHECK(trt_GetCPInfo(50220, &ci) == 0 && trt_GetLastError() == 87,
          "GetCPInfo unimplemented fails");
    // CPINFOEXW: max, def[2], lead[12], unicode_default, codepage, name[260]
    u8 ex[544];
    memset(ex, 0xAA, sizeof(ex));
    CHECK(trt_GetCPInfoExW(932, 0, ex) == 1, "GetCPInfoExW 932");
    CHECK(*(u32*)ex == 2 && *(u16*)(ex + 18) == 0x30FB &&
              *(u32*)(ex + 20) == 932 && *(u16*)(ex + 24) == '9',
          "GetCPInfoExW fields");
    u8 exa[284];
    memset(exa, 0xAA, sizeof(exa));
    CHECK(trt_GetCPInfoExA(1251, 0, exa) == 1 && *(u32*)exa == 1 &&
              *(u32*)(exa + 20) == 1251 && exa[24] == '1',
          "GetCPInfoExA 1251");
    trt_SetLastError(0);
    CHECK(trt_GetCPInfoExW(50220, 0, ex) == 0 && trt_GetLastError() == 87,
          "GetCPInfoExW unimplemented fails");
    CHECK(trt_IsDBCSLeadByteEx(932, 0x82) == 1, "lead byte 932");
    CHECK(trt_IsDBCSLeadByteEx(1252, 0x82) == 0, "no lead byte SBCS");
    CHECK(trt_IsDBCSLeadByteEx(1361, 0x84) == 0,
          "Johab lead bytes no longer claimed (unimplemented)");
    CHECK(trt_IsDBCSLeadByte(0x82) == 0, "IsDBCSLeadByte ACP=1252");
  }

  // ---- activeCodePage manifest -> GetACP / CP_ACP ----
  {
    u32 cp = 0;
    CHECK(trt_GetACP() == 1252, "GetACP default 1252");
    CHECK(trt_cp_parse_active_codepage("UTF-8", &cp) == 1 && cp == 65001,
          "parse activeCodePage UTF-8");
    CHECK(trt_cp_parse_active_codepage(" 932 ", &cp) == 1 && cp == 932,
          "parse activeCodePage numeric");
    CHECK(trt_cp_parse_active_codepage("bogus", &cp) == 0, "parse bogus fails");
    CHECK(trt_cp_parse_active_codepage("50220", &cp) == 0,
          "parse unimplemented numeric fails");
    CHECK(trt_cp_set_active_acp(65001) == 1 && trt_GetACP() == 65001,
          "GetACP reflects UTF-8 manifest");
    const char utf8[] = "\xe3\x81\x82";  // a
    const u16 a_w[] = {0x3042};
    CHECK(mb_eq(0 /*CP_ACP*/, utf8, 3, a_w, 1), "CP_ACP decodes UTF-8");
    char buf[16];
    int n = trt_WideCharToMultiByte(0, 0, a_w, 1, buf, 16, nullptr, nullptr);
    CHECK(n == 3 && memcmp(buf, utf8, 3) == 0, "CP_ACP encodes UTF-8");
    CHECK(trt_cp_set_active_acp(932) == 1 && trt_GetACP() == 932,
          "GetACP reflects 932 manifest");
    CHECK(trt_IsDBCSLeadByte(0x82) == 1, "IsDBCSLeadByte follows ACP");
    CHECK(mb_eq(0, "\x82\xa0", 2, a_w, 1), "CP_ACP decodes Shift-JIS");
    trt_cp_reset();
    CHECK(trt_GetACP() == 1252, "reset restores 1252");
  }

  // ---- exhaustive table sweep: decode -> encode -> decode is stable ----
  {
    const u32 cps[] = {437, 720, 737, 775, 850, 852, 855, 857, 858, 860,
                       861, 862, 863, 864, 865, 866, 869, 874, 932, 936,
                       949, 950, 1250, 1251, 1252, 1253, 1254, 1255, 1256,
                       1257, 1258, 10000, 20127, 20866, 21866, 28591, 28592,
                       28593, 28594, 28595, 28596, 28597, 28598, 28599,
                       28600, 28603, 28604, 28605};
    long checked = 0;
    for (u32 cp : cps) {
      trt_cp_info_out info;
      CHECK(trt_cp_get_info(cp, &info) == 1, "info for implemented CP");
      if (info.max_char_size == 2) {
        for (int i = 0; i + 1 < 12 && info.lead_byte[i]; i += 2) {
          for (int lead = info.lead_byte[i]; lead <= info.lead_byte[i + 1];
               ++lead) {
            for (int trail = 0x40; trail < 0xFF; ++trail) {
              if (trail == 0x7F) continue;
              char bytes[2] = {(char)lead, (char)trail};
              u16 w[2];
              int n = trt_MultiByteToWideChar(cp, 8, bytes, 2, w, 2);
              if (n == 0) continue;  // unmapped pair: honest failure
              if (n != 1) { CHECK(false, "DBCS pair -> 1 wide char"); continue; }
              char back[4];
              int used = 0;
              int m = trt_WideCharToMultiByte(cp, 0, w, 1, back, 4, nullptr,
                                              &used);
              u16 w2[2];
              int n2 = (m > 0 && !used)
                           ? trt_MultiByteToWideChar(cp, 8, back, m, w2, 2)
                           : 0;
              if (!(n2 == 1 && w2[0] == w[0]))
                CHECK(false, "DBCS round-trip stable");
              ++checked;
            }
          }
        }
      } else {
        for (int b = 0x80; b < 0x100; ++b) {
          char byte = (char)b;
          u16 w[2];
          int n = trt_MultiByteToWideChar(cp, 8, &byte, 1, w, 2);
          if (n == 0) continue;  // undefined byte
          char back[4];
          int used = 0;
          int m = trt_WideCharToMultiByte(cp, 0, w, 1, back, 4, nullptr, &used);
          u16 w2[2];
          int n2 = (m > 0 && !used)
                       ? trt_MultiByteToWideChar(cp, 8, back, m, w2, 2)
                       : 0;
          if (!(n2 == 1 && w2[0] == w[0]))
            CHECK(false, "SBCS round-trip stable");
          ++checked;
        }
      }
    }
    printf("codepages: %ld mapped sequences round-tripped\n", checked);
    CHECK(checked > 60000, "DBCS tables are dense, not stubs");
  }


  // ---- fonts-ime-locale tests: codepage vectors ----
  {
    u16 buf[64];
    char cbuf[64];
    // UTF-8 invalid sequences: overlong, surrogate, >U+10FFFF, truncated.
    CHECK(trt_MultiByteToWideChar(65001, 8, "\xc0\xaf", 2, buf, 64) == 0 &&
              trt_GetLastError() == 1113,
          "UTF-8 overlong rejected under MB_ERR_INVALID_CHARS");
    CHECK(trt_MultiByteToWideChar(65001, 8, "\xed\xa0\x80", 3, buf, 64) == 0,
          "UTF-8 surrogate encoding rejected");
    CHECK(trt_MultiByteToWideChar(65001, 8, "\xf4\x90\x80\x80", 4, buf, 64) == 0,
          "UTF-8 >U+10FFFF rejected");
    CHECK(trt_MultiByteToWideChar(65001, 8, "\xe2\x82", 2, buf, 64) == 0,
          "UTF-8 truncated sequence rejected");
    int n = trt_MultiByteToWideChar(65001, 0, "\xc0\xaf", 2, buf, 64);
    CHECK(n >= 1 && buf[0] == 0xFFFD, "UTF-8 invalid -> U+FFFD without flag");
    // DBCS invalid trail: lead consumed alone, trail re-read.
    n = trt_MultiByteToWideChar(932, 0, "\x82\x20", 2, buf, 64);
    CHECK(n == 2 && buf[0] == 0xFFFD && buf[1] == 0x20,
          "932 invalid trail byte re-read as ASCII");
    CHECK(trt_MultiByteToWideChar(936, 8, "\x81\x3f", 2, buf, 64) == 0,
          "936 invalid trail rejected under flag");
    // CP1252 undefined byte.
    CHECK(trt_MultiByteToWideChar(1252, 8, "\x8d", 1, buf, 64) == 0,
          "1252 undefined 0x8D rejected under flag");
    // UTF-16/32 codepages.
    const char u16le[] = {'A',0,0x42,0x30};  // A + U+3042 LE
    const u16 want16[] = {0x0041, 0x3042};
    CHECK(mb_eq(1200, u16le, 4, want16, 2), "1200 UTF-16LE decode");
    CHECK(wc_eq(1200, want16, 2, u16le, 4), "1200 UTF-16LE encode");
    const char u16be[] = {0,'A',0x30,0x42};
    CHECK(mb_eq(1201, u16be, 4, want16, 2), "1201 UTF-16BE decode");
    const char u32le[] = {'A',0,0,0, 0x00,(char)0xF6,0x01,0};  // A + U+1F600
    const u16 want32[] = {0x0041, 0xD83D, 0xDE00};
    CHECK(mb_eq(12000, u32le, 8, want32, 3), "12000 UTF-32LE decode pair");
    trt_cp_info_out info;
    CHECK(trt_cp_get_info(1200, &info) == 1 && info.max_char_size == 2,
          "GetCPInfo 1200");
    // MB_COMPOSITE / MB_PRECOMPOSED (1252 e-acute byte 0xE9).
    n = trt_MultiByteToWideChar(1252, 2 /*MB_COMPOSITE*/, "\xe9", 1, buf, 64);
    CHECK(n == 2 && buf[0] == 'e' && buf[1] == 0x0301,
          "MB_COMPOSITE decomposes e-acute");
    // WC_DISCARDNS / WC_COMPOSITECHECK.
    const u16 e_acute[] = {'e', 0x0301};
    n = trt_WideCharToMultiByte(1252, 0x10 /*WC_DISCARDNS*/, e_acute, 2,
                                cbuf, 64, nullptr, nullptr);
    CHECK(n == 1 && cbuf[0] == 'e', "WC_DISCARDNS drops combining mark");
    n = trt_WideCharToMultiByte(1252, 0x200 /*WC_COMPOSITECHECK*/, e_acute,
                                2, cbuf, 64, nullptr, nullptr);
    CHECK(n == 1 && (u8)cbuf[0] == 0xE9,
          "WC_COMPOSITECHECK composes before encode");
  }

  // ---- locale strings: real per-locale data ----
  {
    auto loc_w = [](u32 lcid, u32 type, u16* out, int cap) {
      return trt_GetLocaleInfoW(lcid, type, out, cap);
    };
    auto eq_ascii = [](const u16* w, const char* a) {
      int i = 0;
      while (a[i]) { if (w[i] != (u16)a[i]) return false; ++i; }
      return w[i] == 0;
    };
    u16 out[128];
    CHECK(loc_w(0x0409, 0x000E, out, 128) == 2 && eq_ascii(out, "."),
          "en-US decimal point");
    CHECK(loc_w(0x0407, 0x000E, out, 128) == 2 && eq_ascii(out, ","),
          "de-DE decimal comma");
    CHECK(loc_w(0x0407, 0x000F, out, 128) == 2 && eq_ascii(out, "."),
          "de-DE thousands dot");
    CHECK(loc_w(0x0407, 0x001F, out, 128) > 0 && eq_ascii(out, "dd.MM.yyyy"),
          "de-DE short date");
    CHECK(loc_w(0x0411, 0x001F, out, 128) > 0 && eq_ascii(out, "yyyy/MM/dd"),
          "ja-JP short date");
    CHECK(loc_w(0x0411, 0x0019, out, 128) == 2 && eq_ascii(out, "0"),
          "ja-JP currency digits 0 (0x19)");
    CHECK(loc_w(0x0409, 0x0018, out, 128) == 4 && eq_ascii(out, "3;0"),
          "SMONGROUPING is 0x18, not currency digits");
    // Native language name decodes UTF-8 -> UTF-16 (was mojibake).
    const int nn = loc_w(0x0411, 0x0004, out, 128);
    CHECK(nn == 4 && out[0] == 0x65E5 && out[1] == 0x672C && out[2] == 0x8A9E,
          "ja-JP native name is real UTF-16");
    // German month name.
    CHECK(loc_w(0x0407, 0x0038, out, 128) > 0 && eq_ascii(out, "Januar"),
          "de-DE January");
    CHECK(loc_w(0x0407, 0x002A, out, 128) > 0 && eq_ascii(out, "Montag"),
          "de-DE Monday");
    // Numeric RETURN_NUMBER.
    u32 num = 99;
    CHECK(trt_GetLocaleInfoW(0x0411, 0x0019 | 0x20000000u, (u16*)&num, 2) == 2 &&
              num == 0,
          "ja-JP ICURRDIGITS numeric 0");
    // GetLocaleInfoA through the locale codepage.
    char aout[64];
    CHECK(trt_GetLocaleInfoA(0x0407, 0x000E, aout, 64) == 2 &&
              aout[0] == ',' && aout[1] == 0,
          "GetLocaleInfoA de-DE decimal");
    CHECK(trt_GetLocaleInfoA(0x0407, 0x000E, aout, 1) == 0 &&
              trt_GetLastError() == 122,
          "GetLocaleInfoA too-small buffer -> 122");
    // Thread locale state.
    CHECK(trt_SetThreadLocale(0x0407) == 1 && trt_GetThreadLocale() == 0x0407,
          "SetThreadLocale stores");
    CHECK(trt_SetThreadLocale(0x0409) == 1 && trt_GetThreadLocale() == 0x0409,
          "SetThreadLocale restores en-US");
    CHECK(trt_SetThreadLocale(0x9999) == 0, "SetThreadLocale invalid fails");
  }

  // ---- LCMapString / CompareString ----
  {
    u16 out[64];
    const u16 mixed[] = {'H','e','l','l','o',0x00C9,0};  // HelloÉ
    int n = trt_LCMapStringW(0x0409, 0x200 /*LOWERCASE*/, mixed, -1, out, 64);
    CHECK(n == 7 && out[0] == 'h' && out[5] == 0x00E9 && out[6] == 0,
          "LCMapStringW lowercase Latin-1");
    n = trt_LCMapStringW(0x0409, 0x100 /*UPPERCASE*/, mixed, 6, out, 64);
    CHECK(n == 6 && out[1] == 'E' && out[5] == 0x00C9,
          "LCMapStringW uppercase");
    CHECK(trt_LCMapStringW(0x0409, 0x200, mixed, -1, out, 3) == 0 &&
              trt_GetLastError() == 122,
          "LCMapStringW too-small dst -> 0/122, not truncated");
    CHECK(trt_LCMapStringW(0x0409, 0x400 /*SORTKEY*/, mixed, -1, out, 64) == 0 &&
              trt_GetLastError() == 1004,
          "LCMapStringW SORTKEY fails named, not silent copy");
    const u16 kana[] = {0x30A2, 0x30A4, 0};  // katakana a i
    n = trt_LCMapStringW(0x0411, 0x100000 /*HIRAGANA*/, kana, -1, out, 64);
    CHECK(n == 3 && out[0] == 0x3042 && out[1] == 0x3044,
          "LCMapStringW katakana -> hiragana");
    const u16 ascii[] = {'A','1',0};
    n = trt_LCMapStringW(0x0409, 0x800000 /*FULLWIDTH*/, ascii, -1, out, 64);
    CHECK(n == 3 && out[0] == 0xFF21 && out[1] == 0xFF11,
          "LCMapStringW fullwidth");
    char aout[64];
    n = trt_LCMapStringA(0x0409, 0x100, "aBc", -1, aout, 64);
    CHECK(n == 4 && memcmp(aout, "ABC", 4) == 0, "LCMapStringA uppercase");

    const u16 resume[] = {'r','e','s','u','m','e',0};
    const u16 resume_acc[] = {'r',0x00E9,'s','u','m',0x00E9,0};
    CHECK(trt_CompareStringW(0x0409, 0, resume, -1, resume, -1) == 2,
          "CompareStringW equal");
    CHECK(trt_CompareStringW(0x0409, 0, resume, -1, resume_acc, -1) == 1,
          "CompareStringW unaccented before accented");
    CHECK(trt_CompareStringW(0x0409, 0x2 /*IGNORENONSPACE*/, resume, -1,
                             resume_acc, -1) == 2,
          "CompareStringW IGNORENONSPACE equal");
    const u16 upper[] = {'A','B','C',0};
    const u16 lower[] = {'a','b','c',0};
    CHECK(trt_CompareStringW(0x0409, 0x1 /*IGNORECASE*/, upper, -1,
                             lower, -1) == 2,
          "CompareStringW IGNORECASE equal");
    const u16 punct[] = {'a','-','b',0};
    const u16 nopunct[] = {'a','b',0};
    CHECK(trt_CompareStringW(0x0409, 0x4 /*IGNORESYMBOLS*/, punct, -1,
                             nopunct, -1) == 2,
          "CompareStringW IGNORESYMBOLS equal");
    const u16 full[] = {0xFF21,0};
    const u16 half[] = {'A',0};
    CHECK(trt_CompareStringW(0x0409, 0x20000 /*IGNOREWIDTH*/ | 0x1, full, -1,
                             half, -1) == 2,
          "CompareStringW IGNOREWIDTH equal");
    CHECK(trt_CompareStringW(0x0409, 0x80000000u, upper, -1, lower, -1) == 0,
          "CompareStringW unknown flag -> 0");
  }

  trt_cp_reset();
  if (g_fail) {
    printf("test_codepages: %d FAILURES\n", g_fail);
    return 1;
  }
  printf("test_codepages: ALL PASS\n");
  return 0;
}
