// tiramisu/src/trt/codepage.h
// Real codepage conversion (media audit 2026-12-22 fix 2).
//
// Before this, MultiByteToWideChar/WideCharToMultiByte decoded EVERY
// codepage as CP1252 while IsValidCodePage/GetCPInfo/IsDBCSLeadByteEx
// claimed DBCS support — Japanese/Korean/Chinese/Russian titles got
// mojibake text and filenames. Now:
//   * DBCS 932 (Shift-JIS), 936 (GBK), 949 (UHC), 950 (Big5) convert with
//     real lead/trail tables (codepage_tables.inc, generated).
//   * Single-byte 437/720/737/775/850/852/855/857/858/860-866/869/874,
//     1250-1258, 10000, 20866, 21866, 28591-28600/28603-28605, 20127.
//   * UTF-8 (65001) with MB_ERR_INVALID_CHARS / WC_ERR_INVALID_CHARS.
//   * A codepage we do not implement FAILS (return 0, ERROR_INVALID_PARAMETER,
//     logged) instead of silently decoding as CP1252. IsValidCodePage keeps
//     the broad Windows list so UCRT locale creation does not throw; the
//     conversion/GetCPInfo answers are the honest subset.
//   * The process ANSI codepage starts at 1252 and follows the executable
//     manifest's <activeCodePage> (UTF-8 or a numeric implemented CP),
//     installed by bridge_actctx when the process-default manifest loads.
//     GetACP and CP_ACP/CP_THREAD_ACP conversions reflect it.
#ifndef TIRAMISU_CODEPAGE_H
#define TIRAMISU_CODEPAGE_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Process ANSI codepage (GetACP). Default 1252.
u32 trt_cp_active_acp(void);
// Set it (manifest install / tests). Only implemented CPs or 65001 stick;
// returns 1 on success, 0 (unchanged) otherwise.
int trt_cp_set_active_acp(u32 cp);
// Back to 1252 (launch reset / test isolation).
void trt_cp_reset(void);

// Resolve CP_ACP(0)/CP_OEMCP(1)/CP_MACCP(2)/CP_THREAD_ACP(3) to a concrete
// codepage. Returns 1 and writes *resolved when conversion is implemented
// for it, else 0.
int trt_cp_resolve(u32 cp, u32* resolved);
int trt_cp_is_implemented(u32 cp);
// Broad Windows list for IsValidCodePage (locale boot), implemented or not.
int trt_cp_is_valid_windows(u32 cp);
// DBCS lead-byte test against the resolved codepage (0 for SBCS/UTF-8/
// unimplemented — we no longer claim lead bytes we cannot decode).
int trt_cp_lead_byte(u32 cp, u8 ch);

typedef struct trt_cp_info_out {
  u32 max_char_size;
  u8 default_char[2];
  u8 lead_byte[12];
  u16 unicode_default_char;
  u32 codepage;      // resolved codepage
  const char* name;  // CPINFOEX CodePageName text
} trt_cp_info_out;
// Fill CPINFO/CPINFOEX data. Returns 0 for an unimplemented codepage.
int trt_cp_get_info(u32 cp, trt_cp_info_out* out);

// Parse a manifest <activeCodePage> value: "UTF-8"/"UTF8" or a decimal
// implemented codepage. Returns 1 and writes *out on success.
int trt_cp_parse_active_codepage(const char* text, u32* out);

// Conversion cores behind trt_MultiByteToWideChar/trt_WideCharToMultiByte
// (bridge_sys.cpp). Win32 semantics: size query when dstlen==0,
// ERROR_INSUFFICIENT_BUFFER (122) + return 0 when dst is too small,
// ERROR_NO_UNICODE_TRANSLATION (1113) on invalid input under the
// ERR_INVALID_CHARS flags, ERROR_INVALID_PARAMETER (87) /
// ERROR_INVALID_FLAGS (1004) on bad arguments.
int trt_cp_mb_to_wide(u32 cp, u32 flags, const char* src, int srclen,
                      u16* dst, int dstlen);
int trt_cp_wide_to_mb(u32 cp, u32 flags, const u16* src, int srclen,
                      char* dst, int dstlen, const char* def, void* used);

#ifdef __cplusplus
}
#endif

#endif
