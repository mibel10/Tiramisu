// trt_msvcp140_core.inc — shared msvcp120 / msvcp140 iostream/locale/MP core
// for the Wine-port "having" engine (modules 2 & 3).
//
// Included by src/trt/bridge_msvcrt.cpp (compiled into libtrt.a). DEFINES
// every trt_msvcp140_* and trt_msvcp120_* function declared in
// src/trt/bridge_msvcrt.h — the single shared host implementation used by BOTH:
//   - PE64 bridge tables (k_msvcp140_fns & k_msvcp120_fns in bridge_msvcrt.cpp)
//   - PE32 trap lane (x86_special_msvcp140 in x86_bridge.cpp / x86_msvcp140.inc)
// Parameterized by env->msvcp_ver (140 vs 120, e.g. locale sizeof 8/16 vs 4/8).
// One implementation, two calling conventions; never duplicate logic.
//
// Wine source: dlls/msvcp90/{ios.c, locale.c, string.c, exception.c, msvcp90.h}
// compiled for _MSVCP_VER=120 / 140 per dlls/msvcp{120,140}/Makefile.in at
// pinned commit 42c95e676ec8 (wine-mirror/wine, Release 12.0-rc1, 2026-12-04).
// Attribution: see THIRD-PARTY.md and THIRD_PARTY_NOTICES.md (LGPL-2.1).
//
// POSIX->UWP adapter mapping (~/workspace/wine-port-design.md section 3):
// - pthreads/locks: Wine mutex/lock -> env->mtx_lock/unlock (PE32 shares
//   x86_crt_state::guest_mtx used by _Mtx_*; PE64 uses host recursive_mutex).
//   No pthread_* in ported code.
// - Heap/pointers: Wine operator_new/delete -> env->alloc/free_mem (PE64 uses
//   budgeted crt_malloc/crt_free; PE32 uses x86_guest_alloc/x86_guest_free).
//   No host pointers ever appear in PE32 guest memory.
// - C++ EH throw: Wine _CxxThrowException -> existing crt__CxxThrowException
//   (PE64) / x86_raise_guest_or_halt 0xE06D7363 (PE32). Catch/unwind out of scope.
// - Locale/facets: Wine locale.c -> codecvt<char> pass-through, codecvt<wchar>
//   UTF-16/byte conversion (page 0 C-locale + 65001 UTF-8), _Locimp facet vector
//   store (_New_Locimp / _Locimp_Addfac), locale pointer management for imbue,
//   C-locale portable float/double/int/bool formatting & parsing.
// - _Yarn<char>::op= / _New_Locimp: not in Wine msvcp90.spec; verified against
//   MSVC ABI and Wine internal string.c:1633 / locale.c:12164 layouts.
// - _MP_*: Wine msvcp140.spec @ 42c95e676ec8 marks these @ stub; implemented
//   as pure 5x32-bit-limb arithmetic matching MSVC STL <random> _MP_arr.

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>

namespace {

enum msvcp140_fmtflags : i32 {
  kFmtSkipws = 0x0001,
  kFmtUnitbuf = 0x0002,
  kFmtUppercase = 0x0004,
  kFmtShowbase = 0x0008,
  kFmtShowpoint = 0x0010,
  kFmtShowpos = 0x0020,
  kFmtLeft = 0x0040,
  kFmtRight = 0x0080,
  kFmtInternal = 0x0100,
  kFmtDec = 0x0200,
  kFmtOct = 0x0400,
  kFmtHex = 0x0800,
  kFmtScientific = 0x1000,
  kFmtFixed = 0x2000,
  kFmtBoolalpha = 0x4000,
  kFmtAdjustfield = kFmtLeft | kFmtRight | kFmtInternal,
  kFmtBasefield = kFmtDec | kFmtOct | kFmtHex,
  kFmtFloatfield = kFmtFixed | kFmtScientific,
  kFmtMask = 0xffff
};

enum msvcp140_iostate : i32 {
  kIoGoodbit = 0x00,
  kIoEofbit = 0x01,
  kIoFailbit = 0x02,
  kIoBadbit = 0x04,
  kIoHardfail = 0x10,
  kIoMask = 0x17
};

enum msvcp140_openmode : i32 {
  kModeIn = 0x01,
  kModeOut = 0x02
};

enum msvcp140_seekdir : i32 {
  kSeekBeg = 0x0,
  kSeekCur = 0x1,
  kSeekEnd = 0x2
};

enum msvcp140_codecvt_res : i32 {
  kCodecvtOk = 0,
  kCodecvtPartial = 1,
  kCodecvtError = 2,
  kCodecvtNoconv = 3
};

constexpr i32 kLcCtype = 2;
constexpr u64 kLocaleLockKey = 0x7FFE1201ULL;

struct msvcp140_abi_offsets {
  // basic_streambuf<char>
  u32 sb_rbuf, sb_wbuf, sb_prbuf, sb_pwbuf;
  u32 sb_rpos, sb_wpos, sb_prpos, sb_pwpos;
  u32 sb_rsize, sb_wsize, sb_prsize, sb_pwsize;
  u32 sb_loc;
  u32 sb_size;
  // ios_base
  u32 ib_stdstr, ib_state, ib_except, ib_fmtfl;
  u32 ib_prec, ib_wide, ib_arr, ib_calls, ib_loc;
  // basic_ios<char>
  u32 bios_strbuf, bios_stream, bios_fillch, bios_size;
  // basic_istream<char> & basic_iostream<char>
  u32 is_chcount;
  u32 iostream_base2;
  // locale, _Yarn<char>, locale::facet, _Locimp, _Cvtvec, codecvt<wchar>
  u32 loc_size;
  u32 loc_ptr_off;
  u32 yarn_null_off;
  u32 yarn_size;
  u32 facet_refs;
  u32 facet_size;
  u32 locimp_facetvec;
  u32 locimp_facet_cnt;
  u32 locimp_catmask;
  u32 locimp_transparent;
  u32 locimp_name;
  u32 locimp_size;
  u32 codecvt_cvt;
  u32 codecvt_size;
};

static inline msvcp140_abi_offsets get_abi_offsets(bool is_64, u32 msvcp_ver = 140) {
  const bool ver140 = (msvcp_ver == 0 || msvcp_ver >= 140);
  if (is_64) {
    return {
        /* sb */ 8, 16, 24, 32, 40, 48, 56, 64, 72, 76, 80, 88, 96, 104,
        /* ib */ 8, 16, 20, 24, 32, 40, 48, 56, 64,
        /* bios */ 72, 80, 88, 96,
        /* is / iostream */ 8, 16,
        /* loc */ ver140 ? 16u : 8u, ver140 ? 8u : 0u,
        /* yarn / facet */ 8, 16, 8, 16,
        /* locimp */ 16, 24, 32, 36, 40, 56,
        /* codecvt<wchar> */ 16, 64,
    };
  }
  return {
      /* sb */ 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56,
      /* ib */ 8, 12, 16, 20, 24, 32, 40, 44, 48,
      /* bios */ 56, 60, 64, 72,
      /* is / iostream */ 8, 16,
      /* loc */ ver140 ? 8u : 4u, ver140 ? 4u : 0u,
      /* yarn / facet */ 4, 8, 4, 8,
      /* locimp */ 8, 12, 16, 20, 24, 32,
      /* codecvt<wchar> */ 8, 52,
  };
}

static inline msvcp140_abi_offsets get_abi_offsets_env(const trt_msvcp140_env* env) {
  return get_abi_offsets(env->is_64, env->msvcp_ver);
}

static inline u64 get_basic_ios_va(const trt_msvcp140_env* env, u64 stream_va) {
  if (!stream_va) return 0;
  const u64 vbtable_va = env->read_ptr(env->user, stream_va);
  if (!vbtable_va) return 0;
  const i32 disp = env->read_i32(env->user, vbtable_va + 4);
  if (disp <= 0 || disp > 4096) return 0;
  return stream_va + (u64)disp;
}

static inline void write_fpos_invalid(const trt_msvcp140_env* env, u64 ret_va) {
  if (!ret_va) return;
  env->write_i64(env->user, ret_va + 0, -1);
  env->write_i64(env->user, ret_va + 8, 0);
  env->write_i64(env->user, ret_va + 16, 0);
}

static inline bool fpos_is_invalid(const trt_msvcp140_env* env, u64 fpos_va) {
  if (!fpos_va) return true;
  return env->read_i64(env->user, fpos_va + 0) == -1 &&
         env->read_i64(env->user, fpos_va + 8) == 0 &&
         env->read_i32(env->user, fpos_va + 16) == 0;
}

static inline i64 sb_gnavail(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off, u64 sb_va) {
  const u64 prpos = env->read_ptr(env->user, sb_va + off.sb_prpos);
  if (!prpos) return 0;
  if (!env->read_ptr(env->user, prpos)) return 0;
  const u64 prsize = env->read_ptr(env->user, sb_va + off.sb_prsize);
  return prsize ? (i64)env->read_i32(env->user, prsize) : 0;
}

static inline i64 sb_pnavail(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off, u64 sb_va) {
  const u64 pwpos = env->read_ptr(env->user, sb_va + off.sb_pwpos);
  if (!pwpos) return 0;
  if (!env->read_ptr(env->user, pwpos)) return 0;
  const u64 pwsize = env->read_ptr(env->user, sb_va + off.sb_pwsize);
  return pwsize ? (i64)env->read_i32(env->user, pwsize) : 0;
}

static inline void sb_gbump_inline(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                   u64 sb_va, i32 delta) {
  const u64 prpos = env->read_ptr(env->user, sb_va + off.sb_prpos);
  const u64 prsize = env->read_ptr(env->user, sb_va + off.sb_prsize);
  if (!prpos || !prsize) return;
  const u64 cur = env->read_ptr(env->user, prpos);
  const i32 cnt = env->read_i32(env->user, prsize);
  env->write_ptr(env->user, prpos, (u64)((i64)cur + delta));
  env->write_i32(env->user, prsize, cnt - delta);
}

static inline void sb_pbump_inline(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                   u64 sb_va, i32 delta) {
  const u64 pwpos = env->read_ptr(env->user, sb_va + off.sb_pwpos);
  const u64 pwsize = env->read_ptr(env->user, sb_va + off.sb_pwsize);
  if (!pwpos || !pwsize) return;
  const u64 cur = env->read_ptr(env->user, pwpos);
  const i32 cnt = env->read_i32(env->user, pwsize);
  env->write_ptr(env->user, pwpos, (u64)((i64)cur + delta));
  env->write_i32(env->user, pwsize, cnt - delta);
}

static inline u16 read_u16_safe(const trt_msvcp140_env* env, u64 va) {
  if (env->read_u16) return env->read_u16(env->user, va);
  return (u16)env->read_u8(env->user, va) | ((u16)env->read_u8(env->user, va + 1) << 8);
}

static inline void write_u16_safe(const trt_msvcp140_env* env, u64 va, u16 val) {
  if (env->write_u16) {
    env->write_u16(env->user, va, val);
    return;
  }
  env->write_u8(env->user, va, (u8)(val & 0xffu));
  env->write_u8(env->user, va + 1, (u8)(val >> 8));
}

static inline i32 sb_sgetc_inline(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                  u64 sb_va) {
  if (!sb_va) return -1;
  if (sb_gnavail(env, off, sb_va) > 0) {
    const u64 prpos = env->read_ptr(env->user, sb_va + off.sb_prpos);
    const u64 cur = prpos ? env->read_ptr(env->user, prpos) : 0;
    return cur ? (i32)env->read_u8(env->user, cur) : -1;
  }
  return env->vcall_sb_underflow ? env->vcall_sb_underflow(env->user, sb_va) : -1;
}

static inline i32 sb_sbumpc_inline(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                   u64 sb_va) {
  if (!sb_va) return -1;
  if (sb_gnavail(env, off, sb_va) > 0) {
    const u64 prpos = env->read_ptr(env->user, sb_va + off.sb_prpos);
    const u64 cur = prpos ? env->read_ptr(env->user, prpos) : 0;
    if (!cur) return -1;
    const i32 ret = (i32)env->read_u8(env->user, cur);
    sb_gbump_inline(env, off, sb_va, 1);
    return ret;
  }
  return env->vcall_sb_uflow ? env->vcall_sb_uflow(env->user, sb_va)
                             : trt_msvcp140_streambuf_uflow(env, sb_va);
}

static inline i32 sb_snextc_inline(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                   u64 sb_va) {
  if (!sb_va) return -1;
  if (sb_gnavail(env, off, sb_va) > 1) {
    sb_gbump_inline(env, off, sb_va, 1);
    return sb_sgetc_inline(env, off, sb_va);
  }
  if (sb_sbumpc_inline(env, off, sb_va) == -1) return -1;
  return sb_sgetc_inline(env, off, sb_va);
}

// ---- basic_streambuf<wchar_t> helpers (element size 2) --------------------
// The wchar streambuf shares the char layout (same offsets, counts in
// ELEMENTS), but pointer arithmetic is in wchar_t units, so the char bump
// helpers (which advance by 1 byte) cannot be reused here.
// A wchar streambuf whose vtable is the char base table has no guest
// override: the wchar base implementation below is authoritative, never the
// char one (which would count bytes as wchars). A real wchar override (a
// vtable whose slot differs from the base slot) wins, like the char vcall
// path. Wine dlls/msvcp90/ios.c (basic_streambuf_wchar_xsgetn/xsputn):
// same get/put-area walk as the char versions, counts in wchar_t ELEMENTS.
static inline void sb_gbump_elem(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                u64 sb_va, i32 delta, i32 elem) {
  const u64 prpos = env->read_ptr(env->user, sb_va + off.sb_prpos);
  const u64 prsize = env->read_ptr(env->user, sb_va + off.sb_prsize);
  if (!prpos || !prsize) return;
  const u64 cur = env->read_ptr(env->user, prpos);
  const i32 cnt = env->read_i32(env->user, prsize);
  env->write_ptr(env->user, prpos, (u64)((i64)cur + (i64)delta * elem));
  env->write_i32(env->user, prsize, cnt - delta);
}

static inline void sb_pbump_elem(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                u64 sb_va, i32 delta, i32 elem) {
  const u64 pwpos = env->read_ptr(env->user, sb_va + off.sb_pwpos);
  const u64 pwsize = env->read_ptr(env->user, sb_va + off.sb_pwsize);
  if (!pwpos || !pwsize) return;
  const u64 cur = env->read_ptr(env->user, pwpos);
  const i32 cnt = env->read_i32(env->user, pwsize);
  env->write_ptr(env->user, pwpos, (u64)((i64)cur + (i64)delta * elem));
  env->write_i32(env->user, pwsize, cnt - delta);
}

static inline bool sb_has_guest_override(const trt_msvcp140_env* env, u64 sb_va,
                                         size_t slot_idx) {
  if (!env || !sb_va || !env->vtable_sb) return false;
  const u64 vptr = env->read_ptr(env->user, sb_va);
  if (!vptr || vptr == env->vtable_sb) return false;
  const u64 fn = env->read_ptr(env->user, vptr + slot_idx * env->ptr_size);
  if (!fn) return false;
  const u64 base_fn = env->read_ptr(env->user, env->vtable_sb + slot_idx * env->ptr_size);
  return fn != base_fn;
}

// Wine dlls/msvcp90/ios.c (basic_ostream_char_sentry_create / destroy @ 42c95e676ec8)
static bool ostream_sentry_create(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                  u64 ostr_va) {
  const u64 bios_va = get_basic_ios_va(env, ostr_va);
  if (!bios_va) return false;
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  if (sb_va && env->vcall_sb_lock) env->vcall_sb_lock(env->user, sb_va);
  const i32 state = env->read_i32(env->user, bios_va + off.ib_state);
  const u64 tie_va = env->read_ptr(env->user, bios_va + off.bios_stream);
  if (state == kIoGoodbit && tie_va) trt_msvcp140_basic_ostream_flush(env, tie_va);
  return env->read_i32(env->user, bios_va + off.ib_state) == kIoGoodbit;
}

static void ostream_sentry_destroy(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                   u64 ostr_va) {
  const u64 bios_va = get_basic_ios_va(env, ostr_va);
  if (!bios_va) return;
  const i32 state = env->read_i32(env->user, bios_va + off.ib_state);
  if (state == kIoGoodbit) trt_msvcp140_basic_ostream_osfx(env, ostr_va);
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  if (sb_va && env->vcall_sb_unlock) env->vcall_sb_unlock(env->user, sb_va);
}

// Wine dlls/msvcp90/ios.c (basic_istream_char_sentry_create / destroy @ 42c95e676ec8)
static bool istream_sentry_create(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                  u64 istr_va, bool noskip = true) {
  const u64 bios_va = get_basic_ios_va(env, istr_va);
  if (!bios_va) return false;
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  if (sb_va && env->vcall_sb_lock) env->vcall_sb_lock(env->user, sb_va);
  return trt_msvcp120_basic_istream_ipfx(env, istr_va, noskip);
}

static void istream_sentry_destroy(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                   u64 istr_va) {
  const u64 bios_va = get_basic_ios_va(env, istr_va);
  if (!bios_va) return;
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  if (sb_va && env->vcall_sb_unlock) env->vcall_sb_unlock(env->user, sb_va);
}

static i32 ostream_emit_padded(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                               u64 bios_va, u64 sb_va, const char* out_str, int len,
                               bool allow_internal_prefix) {
  i32 err_state = kIoGoodbit;
  const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
  const i64 wide = env->read_i64(env->user, bios_va + off.ib_wide);
  i64 pad = (wide > len) ? (wide - len) : 0;
  env->write_i64(env->user, bios_va + off.ib_wide, 0);
  const u8 fill = env->read_u8(env->user, bios_va + off.bios_fillch);
  const i32 adj = fmtfl & kFmtAdjustfield;
  const char* p = out_str;
  int rem = len;

  if (allow_internal_prefix && (adj & kFmtInternal) && rem > 0) {
    if (p[0] == '-' || p[0] == '+') {
      if (trt_msvcp140_streambuf_sputc(env, sb_va, (u8)*p) == -1) err_state = kIoBadbit;
      ++p;
      --rem;
    } else if (rem >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
      if (trt_msvcp140_streambuf_sputc(env, sb_va, (u8)p[0]) == -1 ||
          trt_msvcp140_streambuf_sputc(env, sb_va, (u8)p[1]) == -1) {
        err_state = kIoBadbit;
      }
      p += 2;
      rem -= 2;
    }
  }
  if (err_state == kIoGoodbit && adj != kFmtLeft) {
    while (pad-- > 0) {
      if (trt_msvcp140_streambuf_sputc(env, sb_va, fill) == -1) {
        err_state = kIoBadbit;
        break;
      }
    }
  }
  if (err_state == kIoGoodbit) {
    for (int i = 0; i < rem; ++i) {
      if (trt_msvcp140_streambuf_sputc(env, sb_va, (u8)p[i]) == -1) {
        err_state = kIoBadbit;
        break;
      }
    }
  }
  if (err_state == kIoGoodbit && adj == kFmtLeft) {
    while (pad-- > 0) {
      if (trt_msvcp140_streambuf_sputc(env, sb_va, fill) == -1) {
        err_state = kIoBadbit;
        break;
      }
    }
  }
  return err_state;
}

#ifdef _MSC_VER
static _locale_t c_num_locale() {
  static _locale_t loc = _create_locale(LC_NUMERIC, "C");
  return loc;
}
static inline float c_strtof(const char* s, char** endp) {
  const _locale_t cloc = c_num_locale();
  return cloc ? _strtof_l(s, endp, cloc) : strtof(s, endp);
}
static inline double c_strtod(const char* s, char** endp) {
  const _locale_t cloc = c_num_locale();
  return cloc ? _strtod_l(s, endp, cloc) : strtod(s, endp);
}
#else
static locale_t c_num_locale() {
  static locale_t loc = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
  return loc;
}
static inline float c_strtof(const char* s, char** endp) {
  const locale_t cloc = c_num_locale();
  return cloc ? strtof_l(s, endp, cloc) : strtof(s, endp);
}
static inline double c_strtod(const char* s, char** endp) {
  const locale_t cloc = c_num_locale();
  return cloc ? strtod_l(s, endp, cloc) : strtod(s, endp);
}
#endif

static bool str_ends_utf8_ci(const char* s) {
  if (!s || !*s) return false;
  char low[128];
  size_t n = 0;
  for (; s[n] && n + 1 < sizeof(low); ++n) low[n] = (char)tolower((unsigned char)s[n]);
  low[n] = '\0';
  return strstr(low, ".65001") != nullptr || strstr(low, "utf-8") != nullptr ||
         strstr(low, "utf8") != nullptr;
}

// Numeric value of a digit character in `base` (8/10/16), or -1.
// Wine dlls/msvcp90/locale.c:7457 (num_get_char__Getifld digits table @ 42c95e676ec8).
static int int_digit_val(i32 ch, int base) {
  int v = -1;
  if (ch >= '0' && ch <= '9') v = ch - '0';
  else if (ch >= 'a' && ch <= 'f') v = ch - 'a' + 10;
  else if (ch >= 'A' && ch <= 'F') v = ch - 'A' + 10;
  return (v >= 0 && v < base) ? v : -1;
}

// Wine dlls/msvcp90/locale.c (num_put_char__Ffmt @ 42c95e676ec8)
static void build_double_fmt(char fmt[12], i32 fmtfl) {
  const i32 type = fmtfl & kFmtFloatfield;
  char* p = fmt;
  *p++ = '%';
  if (fmtfl & kFmtShowpos) *p++ = '+';
  if (fmtfl & kFmtShowpoint) *p++ = '#';
  *p++ = '.';
  *p++ = '*';
  if (type == kFmtFixed) {
    *p++ = 'f';
  } else if (type == kFmtScientific) {
    *p++ = (fmtfl & kFmtUppercase) ? 'E' : 'e';
  } else if (type == (kFmtFixed | kFmtScientific)) {
    *p++ = (fmtfl & kFmtUppercase) ? 'A' : 'a';
  } else {
    *p++ = (fmtfl & kFmtUppercase) ? 'G' : 'g';
  }
  *p = '\0';
}

}  // namespace

// ---- Multi-precision arithmetic (_MP_*) -------------------------------------
// Note: Wine dlls/msvcp140/msvcp140.spec @ 42c95e676ec8 marks ?_MP_* as @ stub.
// Pure 5x32-bit-limb arithmetic (u[0..4], radix 2^32) matching MSVC STL <random>
// _MP_arr contract; zero POSIX/OS dependencies.
extern "C" void trt_msvcp140_mp_mul(u64* arr, u64 m0, u64 m1) {
  if (!arr) return;
  const u64 a0 = m0 & 0xffffffffULL;
  const u64 a1 = m0 >> 32;
  const u64 b0 = m1 & 0xffffffffULL;
  const u64 b1 = m1 >> 32;

  const u64 p00 = a0 * b0;
  const u64 p01 = a0 * b1;
  const u64 p10 = a1 * b0;
  const u64 p11 = a1 * b1;

  const u64 d0 = p00 & 0xffffffffULL;
  const u64 mid1 = (p00 >> 32) + (p01 & 0xffffffffULL) + (p10 & 0xffffffffULL);
  const u64 d1 = mid1 & 0xffffffffULL;
  const u64 mid2 = (mid1 >> 32) + (p01 >> 32) + (p10 >> 32) + (p11 & 0xffffffffULL);
  const u64 d2 = mid2 & 0xffffffffULL;
  const u64 d3 = (mid2 >> 32) + (p11 >> 32);

  arr[0] = d0;
  arr[1] = d1;
  arr[2] = d2;
  arr[3] = d3 & 0xffffffffULL;
  arr[4] = d3 >> 32;
}

extern "C" void trt_msvcp140_mp_add(u64* arr, u64 val) {
  if (!arr) return;
  u64 carry = val & 0xffffffffULL;
  u64 sum = arr[0] + carry;
  arr[0] = sum & 0xffffffffULL;
  carry = (sum >> 32) + (val >> 32);
  for (int i = 1; i < 5; ++i) {
    sum = arr[i] + carry;
    arr[i] = sum & 0xffffffffULL;
    carry = sum >> 32;
  }
}

extern "C" void trt_msvcp140_mp_rem(u64* arr, u64 d) {
  if (!arr) return;
  if (d == 0) {
    for (int i = 0; i < 5; ++i) arr[i] = 0;
    return;
  }
  u64 rem = 0;
  for (int limb = 4; limb >= 0; --limb) {
    const u32 w = (u32)(arr[limb] & 0xffffffffULL);
    for (int bit = 31; bit >= 0; --bit) {
      const u64 carry = rem >> 63;
      rem = (rem << 1) | ((u64)(w >> bit) & 1ULL);
      if (carry || rem >= d) rem -= d;
    }
  }
  arr[0] = rem & 0xffffffffULL;
  arr[1] = rem >> 32;
  arr[2] = 0;
  arr[3] = 0;
  arr[4] = 0;
}

extern "C" u64 trt_msvcp140_mp_get(const u64* arr) {
  if (!arr) return 0;
  return (arr[1] << 32) | (arr[0] & 0xffffffffULL);
}

// ---- codecvt<char, char, _Mbstatet> -----------------------------------------
// Wine dlls/msvcp90/locale.c:3364-3373 (codecvt_char_do_in) and 3402-3411
// (codecvt_char_do_out) @ 42c95e676ec8: both set *from_next=from, *to_next=to,
// and return CODECVT_noconv (3) without copying.
extern "C" i32 trt_msvcp140_codecvt_char_in(u64 from_va, u64 from_end_va, u64* from_next_out,
                                             u64 to_va, u64 to_end_va, u64* to_next_out) {
  (void)from_end_va;
  (void)to_end_va;
  if (from_next_out) *from_next_out = from_va;
  if (to_next_out) *to_next_out = to_va;
  return kCodecvtNoconv;
}

extern "C" i32 trt_msvcp140_codecvt_char_out(u64 from_va, u64 from_end_va, u64* from_next_out,
                                              u64 to_va, u64 to_end_va, u64* to_next_out) {
  (void)from_end_va;
  (void)to_end_va;
  if (from_next_out) *from_next_out = from_va;
  if (to_next_out) *to_next_out = to_va;
  return kCodecvtNoconv;
}

// Wine dlls/msvcp90/locale.c (codecvt_char__Getcat): char is the identity
// conversion, so the facet is a bare locale::facet (16 bytes) over the
// codecvt<char> vtable; no _Cvtvec. Category is ctype (2), the same value
// the wchar codecvt _Getcat returns. Creates the facet once; a second call
// with an existing facet leaves it alone.
extern "C" u64 trt_msvcp140_codecvt_char_getcat(const trt_msvcp140_env* env, u64 pfacet_va,
                                                u64 loc_va) {
  (void)loc_va;
  if (!env) return (u64)kLcCtype;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  if (pfacet_va && env->read_ptr(env->user, pfacet_va) == 0) {
    const u64 obj_va = env->alloc(env->user, off.facet_size);
    if (obj_va) {
      env->write_ptr(env->user, obj_va, env->vtable_codecvt_char);
      env->write_i32(env->user, obj_va + off.facet_refs, 0);
      env->write_ptr(env->user, pfacet_va, obj_va);
    }
  }
  return (u64)kLcCtype;
}

// ---- _Xlength_error log helper ----------------------------------------------
// Wine dlls/msvcp90/exception.c (_Xlength_error @ 42c95e676ec8)
extern "C" void trt_msvcp140_xlength_error_log(const char* msg) {
  char buf[256];
  snprintf(buf, sizeof(buf), "msvcp140: _Xlength_error(%s)", msg ? msg : "");
  trt_core_log(buf);
}

// ---- setprecision -----------------------------------------------------------
// Wine dlls/msvcp90/ios.c (setprecision / setprecision_func @ 42c95e676ec8)
extern "C" u64 trt_msvcp140_setprecision(const trt_msvcp140_env* env, u64 ret_va,
                                         u64 pfunc_va, i64 prec) {
  if (!env || !ret_va) return ret_va;
  env->write_ptr(env->user, ret_va + 0, pfunc_va);
  env->write_i64(env->user, ret_va + 8, prec);
  return ret_va;
}

extern "C" void trt_msvcp140_setprecision_apply(const trt_msvcp140_env* env, u64 ios_base_va,
                                                i64 prec) {
  if (!env || !ios_base_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_i64(env->user, ios_base_va + off.ib_prec, prec);
}

// run53 (Spider-Man): setw's _Smanip apply function — writes the width
// (off.ib_wide, same slot ios_base::width reads). Mirrors setprecision_apply.
extern "C" void trt_msvcp140_setw_apply(const trt_msvcp140_env* env, u64 ios_base_va,
                                        i64 w) {
  if (!env || !ios_base_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_i64(env->user, ios_base_va + off.ib_wide, w);
}

// ---- basic_streambuf<char> --------------------------------------------------
// Wine dlls/msvcp90/ios.c (basic_streambuf_char_* @ 42c95e676ec8)
extern "C" void trt_msvcp140_streambuf_setp(const trt_msvcp140_env* env, u64 self_va,
                                            u64 first, u64 next, u64 last) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_ptr(env->user, self_va + off.sb_wbuf, first);
  env->write_ptr(env->user, self_va + off.sb_wpos, next);
  env->write_i32(env->user, self_va + off.sb_wsize, (i32)((i64)last - (i64)next));
}

extern "C" void trt_msvcp140_streambuf_setg(const trt_msvcp140_env* env, u64 self_va,
                                            u64 first, u64 next, u64 last) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_ptr(env->user, self_va + off.sb_rbuf, first);
  env->write_ptr(env->user, self_va + off.sb_rpos, next);
  env->write_i32(env->user, self_va + off.sb_rsize, (i32)((i64)last - (i64)next));
}

extern "C" void trt_msvcp140_streambuf_init_empty(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_ptr(env->user, self_va + off.sb_prbuf, self_va + off.sb_rbuf);
  env->write_ptr(env->user, self_va + off.sb_pwbuf, self_va + off.sb_wbuf);
  env->write_ptr(env->user, self_va + off.sb_prpos, self_va + off.sb_rpos);
  env->write_ptr(env->user, self_va + off.sb_pwpos, self_va + off.sb_wpos);
  env->write_ptr(env->user, self_va + off.sb_prsize, self_va + off.sb_rsize);
  env->write_ptr(env->user, self_va + off.sb_pwsize, self_va + off.sb_wsize);
  trt_msvcp140_streambuf_setp(env, self_va, 0, 0, 0);
  trt_msvcp140_streambuf_setg(env, self_va, 0, 0, 0);
}

extern "C" void trt_msvcp140_streambuf_init(const trt_msvcp140_env* env, u64 self_va,
                                            u64 gf, u64 gn, u64 gc, u64 pf, u64 pn, u64 pc) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_ptr(env->user, self_va + off.sb_prbuf, gf);
  env->write_ptr(env->user, self_va + off.sb_pwbuf, pf);
  env->write_ptr(env->user, self_va + off.sb_prpos, gn);
  env->write_ptr(env->user, self_va + off.sb_pwpos, pn);
  env->write_ptr(env->user, self_va + off.sb_prsize, gc);
  env->write_ptr(env->user, self_va + off.sb_pwsize, pc);
}

extern "C" u64 trt_msvcp140_streambuf_ctor(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_ptr(env->user, self_va, env->vtable_sb);
  const u64 loc_va = env->alloc(env->user, off.loc_size);
  if (loc_va) {
    for (u32 i = 0; i < off.loc_size; ++i) env->write_u8(env->user, loc_va + i, 0);
  }
  env->write_ptr(env->user, self_va + off.sb_loc, loc_va);
  trt_msvcp140_streambuf_init_empty(env, self_va);
  return self_va;
}

extern "C" void trt_msvcp140_streambuf_dtor(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  if (env->mtx_destroy) env->mtx_destroy(env->user, self_va);
  const u64 loc_va = env->read_ptr(env->user, self_va + off.sb_loc);
  if (loc_va) {
    env->free_mem(env->user, loc_va);
    env->write_ptr(env->user, self_va + off.sb_loc, 0);
  }
}

extern "C" void trt_msvcp140_streambuf_lock(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  if (env->mtx_lock) env->mtx_lock(env->user, self_va);
}

extern "C" void trt_msvcp140_streambuf_unlock(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  if (env->mtx_unlock) env->mtx_unlock(env->user, self_va);
}

extern "C" i32 trt_msvcp140_streambuf_sputc(const trt_msvcp140_env* env, u64 self_va, i32 ch) {
  if (!env || !self_va) return -1;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  if (sb_pnavail(env, off, self_va) > 0) {
    const u64 pwpos = env->read_ptr(env->user, self_va + off.sb_pwpos);
    const u64 cur = env->read_ptr(env->user, pwpos);
    env->write_u8(env->user, cur, (u8)ch);
    sb_pbump_inline(env, off, self_va, 1);
    return (i32)(u8)ch;
  }
  return env->vcall_sb_overflow ? env->vcall_sb_overflow(env->user, self_va, (i32)(u8)ch) : -1;
}

extern "C" i64 trt_msvcp140_streambuf_xsputn(const trt_msvcp140_env* env, u64 self_va,
                                             u64 ptr_va, i64 count) {
  if (!env || !self_va || !ptr_va || count <= 0) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  i64 copied = 0;
  while (copied < count) {
    i64 chunk = sb_pnavail(env, off, self_va);
    if (chunk > count - copied) chunk = count - copied;
    if (chunk > 0) {
      const u64 pwpos = env->read_ptr(env->user, self_va + off.sb_pwpos);
      const u64 dst_va = env->read_ptr(env->user, pwpos);
      void* dst_h = env->host_ptr(env->user, dst_va, (size_t)chunk);
      void* src_h = env->host_ptr(env->user, ptr_va + (u64)copied, (size_t)chunk);
      if (dst_h && src_h) {
        memcpy(dst_h, src_h, (size_t)chunk);
      } else {
        for (i64 i = 0; i < chunk; ++i)
          env->write_u8(env->user, dst_va + (u64)i, env->read_u8(env->user, ptr_va + (u64)copied + (u64)i));
      }
      sb_pbump_inline(env, off, self_va, (i32)chunk);
      copied += chunk;
    } else {
      const u8 ch = env->read_u8(env->user, ptr_va + (u64)copied);
      const i32 r = env->vcall_sb_overflow ? env->vcall_sb_overflow(env->user, self_va, (i32)ch) : -1;
      if (r == -1) break;
      ++copied;
    }
  }
  return copied;
}

extern "C" i64 trt_msvcp140_streambuf_sputn(const trt_msvcp140_env* env, u64 self_va,
                                            u64 ptr_va, i64 count) {
  if (!env || !self_va) return 0;
  if (env->vcall_sb_xsputn) return env->vcall_sb_xsputn(env->user, self_va, ptr_va, count);
  return trt_msvcp140_streambuf_xsputn(env, self_va, ptr_va, count);
}

// Wine dlls/msvcp90/ios.c (basic_streambuf_wchar_xsgetn/xsputn): same
// get/put-area walk as the char versions, counts in wchar_t ELEMENTS
// (2 bytes each). A guest wchar override wins; otherwise the wchar base
// implementation runs -- never the char one.
extern "C" i64 trt_msvcp140_streambuf_xsgetn_w(const trt_msvcp140_env* env, u64 self_va,
                                               u64 dst_va, i64 count) {
  if (!env || !self_va || !dst_va || count <= 0) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  i64 copied = 0;
  while (copied < count) {
    i64 chunk = sb_gnavail(env, off, self_va);
    if (chunk > count - copied) chunk = count - copied;
    if (chunk > 0) {
      const u64 prpos = env->read_ptr(env->user, self_va + off.sb_prpos);
      const u64 src_va = env->read_ptr(env->user, prpos);
      void* dst_h = env->host_ptr(env->user, dst_va + (u64)copied * 2, (size_t)chunk * 2);
      void* src_h = env->host_ptr(env->user, src_va, (size_t)chunk * 2);
      if (dst_h && src_h) {
        memcpy(dst_h, src_h, (size_t)chunk * 2);
      } else {
        for (i64 i = 0; i < chunk; ++i)
          write_u16_safe(env, dst_va + (u64)(copied + i) * 2, read_u16_safe(env, src_va + (u64)i * 2));
      }
      sb_gbump_elem(env, off, self_va, (i32)chunk, 2);
      copied += chunk;
    } else {
      // No guest wchar uflow override: the base streambuf underflows to EOF.
      if (!sb_has_guest_override(env, self_va, 7)) break;
      const i32 c = env->vcall_sb_uflow ? env->vcall_sb_uflow(env->user, self_va) : -1;
      if (c == -1) break;
      write_u16_safe(env, dst_va + (u64)copied * 2, (u16)c);
      ++copied;
    }
  }
  return copied;
}

extern "C" i64 trt_msvcp140_streambuf_xsputn_w(const trt_msvcp140_env* env, u64 self_va,
                                               u64 ptr_va, i64 count) {
  if (!env || !self_va || !ptr_va || count <= 0) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  i64 copied = 0;
  while (copied < count) {
    i64 chunk = sb_pnavail(env, off, self_va);
    if (chunk > count - copied) chunk = count - copied;
    if (chunk > 0) {
      const u64 pwpos = env->read_ptr(env->user, self_va + off.sb_pwpos);
      const u64 dst_va = env->read_ptr(env->user, pwpos);
      void* dst_h = env->host_ptr(env->user, dst_va, (size_t)chunk * 2);
      void* src_h = env->host_ptr(env->user, ptr_va + (u64)copied * 2, (size_t)chunk * 2);
      if (dst_h && src_h) {
        memcpy(dst_h, src_h, (size_t)chunk * 2);
      } else {
        for (i64 i = 0; i < chunk; ++i)
          write_u16_safe(env, dst_va + (u64)i * 2,
                         read_u16_safe(env, ptr_va + (u64)(copied + i) * 2));
      }
      sb_pbump_elem(env, off, self_va, (i32)chunk, 2);
      copied += chunk;
    } else {
      // No guest wchar overflow override: the base streambuf cannot grow.
      if (!sb_has_guest_override(env, self_va, 3)) break;
      const u16 ch = read_u16_safe(env, ptr_va + (u64)copied * 2);
      const i32 r = env->vcall_sb_overflow ? env->vcall_sb_overflow(env->user, self_va, (i32)ch) : -1;
      if (r == -1) break;
      ++copied;
    }
  }
  return copied;
}

extern "C" i64 trt_msvcp140_streambuf_sputn_w(const trt_msvcp140_env* env, u64 self_va,
                                              u64 ptr_va, i64 count) {
  if (!env || !self_va) return 0;
  if (env->vcall_sb_xsputn && sb_has_guest_override(env, self_va, 9))
    return env->vcall_sb_xsputn(env->user, self_va, ptr_va, count);
  return trt_msvcp140_streambuf_xsputn_w(env, self_va, ptr_va, count);
}

extern "C" i32 trt_msvcp140_streambuf_uflow(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return -1;
  const i32 u = env->vcall_sb_underflow ? env->vcall_sb_underflow(env->user, self_va) : -1;
  if (u == -1) return -1;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 prpos = env->read_ptr(env->user, self_va + off.sb_prpos);
  if (!prpos) return -1;
  const u64 cur = env->read_ptr(env->user, prpos);
  if (!cur) return -1;
  const i32 ret = (i32)env->read_u8(env->user, cur);
  sb_gbump_inline(env, off, self_va, 1);
  return ret;
}

extern "C" i64 trt_msvcp140_streambuf_xsgetn(const trt_msvcp140_env* env, u64 self_va,
                                             u64 ptr_va, i64 count) {
  if (!env || !self_va || !ptr_va || count <= 0) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  i64 copied = 0;
  while (copied < count) {
    i64 chunk = sb_gnavail(env, off, self_va);
    if (chunk > count - copied) chunk = count - copied;
    if (chunk > 0) {
      const u64 prpos = env->read_ptr(env->user, self_va + off.sb_prpos);
      const u64 src_va = env->read_ptr(env->user, prpos);
      void* dst_h = env->host_ptr(env->user, ptr_va + (u64)copied, (size_t)chunk);
      void* src_h = env->host_ptr(env->user, src_va, (size_t)chunk);
      if (dst_h && src_h) {
        memcpy(dst_h, src_h, (size_t)chunk);
      } else {
        for (i64 i = 0; i < chunk; ++i)
          env->write_u8(env->user, ptr_va + (u64)copied + (u64)i, env->read_u8(env->user, src_va + (u64)i));
      }
      sb_gbump_inline(env, off, self_va, (i32)chunk);
      copied += chunk;
    } else {
      const i32 c = env->vcall_sb_uflow ? env->vcall_sb_uflow(env->user, self_va)
                                        : trt_msvcp140_streambuf_uflow(env, self_va);
      if (c == -1) break;
      env->write_u8(env->user, ptr_va + (u64)copied, (u8)c);
      ++copied;
    }
  }
  return copied;
}

extern "C" i32 trt_msvcp140_streambuf_pbackfail(const trt_msvcp140_env* env, u64 self_va, i32 ch) {
  (void)env;
  (void)self_va;
  (void)ch;
  return -1;
}

extern "C" u64 trt_msvcp140_streambuf_seekoff(const trt_msvcp140_env* env, u64 self_va,
                                              u64 ret_va, i64 off, i32 way, i32 mode) {
  (void)self_va;
  (void)off;
  (void)way;
  (void)mode;
  if (env && ret_va) write_fpos_invalid(env, ret_va);
  return ret_va;
}

extern "C" u64 trt_msvcp140_streambuf_seekpos(const trt_msvcp140_env* env, u64 self_va,
                                              u64 ret_va, u64 pos_va, i32 mode) {
  (void)self_va;
  (void)pos_va;
  (void)mode;
  if (env && ret_va) write_fpos_invalid(env, ret_va);
  return ret_va;
}

extern "C" u64 trt_msvcp140_streambuf_setbuf(const trt_msvcp140_env* env, u64 self_va,
                                             u64 buf_va, i64 count) {
  (void)env;
  (void)buf_va;
  (void)count;
  return self_va;
}

extern "C" i32 trt_msvcp140_streambuf_sync(const trt_msvcp140_env* env, u64 self_va) {
  (void)env;
  (void)self_va;
  return 0;
}

extern "C" void trt_msvcp140_streambuf_imbue(const trt_msvcp140_env* env, u64 self_va,
                                             u64 loc_va) {
  // Wine ios.c:1568: base basic_streambuf::imbue is a virtual hook (pubimbue
  // updates _Plocale before calling imbue). Note: imbue only manages facet ptr.
  (void)env;
  (void)self_va;
  (void)loc_va;
}

// ---- basic_ios<char> --------------------------------------------------------
// Wine dlls/msvcp90/ios.c (basic_ios_char_* / ios_base_* @ 42c95e676ec8)
extern "C" u64 trt_msvcp140_basic_ios_ctor(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return self_va;
  env->write_ptr(env->user, self_va, env->vtable_ios);
  return self_va;
}

extern "C" void trt_msvcp140_basic_ios_init(const trt_msvcp140_env* env, u64 self_va,
                                            u64 strbuf_va, bool isstd) {
  if (!env || !self_va) return;
  (void)isstd;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_ptr(env->user, self_va + off.ib_stdstr, 0);
  env->write_i32(env->user, self_va + off.ib_state, kIoGoodbit);
  env->write_i32(env->user, self_va + off.ib_except, kIoGoodbit);
  env->write_i32(env->user, self_va + off.ib_fmtfl, kFmtSkipws | kFmtDec);
  env->write_i64(env->user, self_va + off.ib_prec, 6);
  env->write_i64(env->user, self_va + off.ib_wide, 0);
  env->write_ptr(env->user, self_va + off.ib_arr, 0);
  env->write_ptr(env->user, self_va + off.ib_calls, 0);
  const u64 loc_va = env->alloc(env->user, off.loc_size);
  if (loc_va) {
    for (u32 i = 0; i < off.loc_size; ++i) env->write_u8(env->user, loc_va + i, 0);
  }
  env->write_ptr(env->user, self_va + off.ib_loc, loc_va);
  env->write_ptr(env->user, self_va + off.bios_strbuf, strbuf_va);
  env->write_ptr(env->user, self_va + off.bios_stream, 0);
  env->write_u8(env->user, self_va + off.bios_fillch, (u8)' ');
  if (!strbuf_va) trt_msvcp140_basic_ios_setstate(env, self_va, kIoBadbit, false);
}

extern "C" void trt_msvcp140_basic_ios_dtor(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 loc_va = env->read_ptr(env->user, self_va + off.ib_loc);
  if (loc_va) {
    env->free_mem(env->user, loc_va);
    env->write_ptr(env->user, self_va + off.ib_loc, 0);
  }
  u64 arr = env->read_ptr(env->user, self_va + off.ib_arr);
  while (arr) {
    const u64 next = env->read_ptr(env->user, arr);
    env->free_mem(env->user, arr);
    arr = next;
  }
  env->write_ptr(env->user, self_va + off.ib_arr, 0);
  u64 calls = env->read_ptr(env->user, self_va + off.ib_calls);
  while (calls) {
    const u64 next = env->read_ptr(env->user, calls);
    env->free_mem(env->user, calls);
    calls = next;
  }
  env->write_ptr(env->user, self_va + off.ib_calls, 0);
}

extern "C" void trt_msvcp140_basic_ios_clear(const trt_msvcp140_env* env, u64 self_va,
                                             i32 state, bool reraise) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 strbuf_va = env->read_ptr(env->user, self_va + off.bios_strbuf);
  const i32 new_state = (state | (strbuf_va ? kIoGoodbit : kIoBadbit)) & kIoMask;
  env->write_i32(env->user, self_va + off.ib_state, new_state);
  const i32 except = env->read_i32(env->user, self_va + off.ib_except);
  const i32 active = new_state & except;
  if (!active || !env->throw_failure) return;
  if (reraise) {
    env->throw_failure(env->user, nullptr, true);
  } else if (active & kIoEofbit) {
    env->throw_failure(env->user, "eofbit is set", false);
  } else if (active & kIoFailbit) {
    env->throw_failure(env->user, "failbit is set", false);
  } else if (active & kIoBadbit) {
    env->throw_failure(env->user, "badbit is set", false);
  } else if (active & kIoHardfail) {
    env->throw_failure(env->user, "_Hardfail is set", false);
  }
}

extern "C" void trt_msvcp140_basic_ios_setstate(const trt_msvcp140_env* env, u64 self_va,
                                                i32 state, bool reraise) {
  if (!env || !self_va) return;
  if (state != kIoGoodbit) {
    const msvcp140_abi_offsets off = get_abi_offsets_env(env);
    const i32 cur = env->read_i32(env->user, self_va + off.ib_state);
    trt_msvcp140_basic_ios_clear(env, self_va, cur | state, reraise);
  }
}

extern "C" u64 trt_msvcp140_basic_ios_rdbuf_get(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  return env->read_ptr(env->user, self_va + off.bios_strbuf);
}

extern "C" u64 trt_msvcp140_basic_ios_tie_get(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  return env->read_ptr(env->user, self_va + off.bios_stream);
}

// Wine dlls/msvcp90/ios.c:5913-5924 (basic_ios_char_rdbuf_set @ 42c95e676ec8):
// store the new streambuf, clear the stream state, return the PREVIOUS buffer.
extern "C" u64 trt_msvcp140_basic_ios_rdbuf_set(const trt_msvcp140_env* env, u64 self_va,
                                                u64 sb_va) {
  if (!env || !self_va) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 old_va = env->read_ptr(env->user, self_va + off.bios_strbuf);
  env->write_ptr(env->user, self_va + off.bios_strbuf, sb_va);
  trt_msvcp140_basic_ios_clear(env, self_va, kIoGoodbit, false);
  return old_va;
}

// Wine dlls/msvcp90/ios.c:5512-5516 (ios_base_bad @ 42c95e676ec8):
// bad() lives on ios_base, whose subobject address is the basic_ios address
// (basic_ios : ios_base puts the base at offset 0 in both ABIs).
extern "C" bool trt_msvcp140_ios_base_bad(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return true;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  return (env->read_i32(env->user, self_va + off.ib_state) & kIoBadbit) != 0;
}

// Wine dlls/msvcp90/ios.c:8394-8398 (basic_istream_char_gcount @ 42c95e676ec8)
extern "C" i64 trt_msvcp140_basic_istream_gcount(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  return env->read_i64(env->user, self_va + off.is_chcount);
}

// Wine dlls/msvcp90/ios.c:8443-8470 (basic_istream_char_seekg_fpos @ 42c95e676ec8)
extern "C" u64 trt_msvcp140_basic_istream_seekg_fpos(const trt_msvcp140_env* env, u64 self_va,
                                                      u64 fpos_va) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const i32 state = env->read_i32(env->user, bios_va + off.ib_state);
  trt_msvcp140_basic_ios_clear(env, bios_va, state & ~kIoEofbit, false);
  if (fpos_va && istream_sentry_create(env, off, self_va, false)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    const u64 ret_va = env->alloc(env->user, 24);
    if (ret_va) {
      write_fpos_invalid(env, ret_va);
      if (sb_va && env->vcall_sb_seekpos) {
        env->vcall_sb_seekpos(env->user, sb_va, ret_va, fpos_va, kModeIn);
      }
      if (fpos_is_invalid(env, ret_va)) {
        trt_msvcp140_basic_ios_setstate(env, bios_va, kIoFailbit, false);
      }
      env->free_mem(env->user, ret_va);
    }
  }
  istream_sentry_destroy(env, off, self_va);
  return self_va;
}

// ---- basic_istream<char> ----------------------------------------------------
// Wine dlls/msvcp90/ios.c (basic_istream_char_* @ 42c95e676ec8)
extern "C" u64 trt_msvcp140_basic_istream_ctor(const trt_msvcp140_env* env, u64 self_va,
                                               u64 strbuf_va, bool isstd, bool noinit,
                                               bool virt_init) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  u64 base_va = 0;
  if (virt_init) {
    env->write_ptr(env->user, self_va, env->vbtable_istream);
    base_va = get_basic_ios_va(env, self_va);
    if (base_va) {
      env->write_i32(env->user, base_va - 4, 0);  // vtordisp = 0
      trt_msvcp140_basic_ios_ctor(env, base_va);
    }
  } else {
    base_va = get_basic_ios_va(env, self_va);
  }
  if (base_va) env->write_ptr(env->user, base_va, env->vtable_istream);
  env->write_i64(env->user, self_va + off.is_chcount, 0);
  if (!noinit && base_va) trt_msvcp140_basic_ios_init(env, base_va, strbuf_va, isstd);
  return self_va;
}

extern "C" u64 trt_msvcp140_basic_istream_read(const trt_msvcp140_env* env, u64 self_va,
                                               u64 dst_va, i64 count) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 state = kIoGoodbit;
  if (istream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    const i64 n = (sb_va && env->vcall_sb_xsgetn)
                      ? env->vcall_sb_xsgetn(env->user, sb_va, dst_va, count)
                      : trt_msvcp140_streambuf_xsgetn(env, sb_va, dst_va, count);
    env->write_i64(env->user, self_va + off.is_chcount, n);
    if (n != count) state |= kIoFailbit | kIoEofbit;
  } else {
    env->write_i64(env->user, self_va + off.is_chcount, 0);
  }
  istream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, state, false);
  return self_va;
}

// Wine dlls/msvcp90/ios.c (basic_istream_wchar_read): same sentry/state/
// gcount discipline as the char read, counts in wchar_t. The guest xsgetn
// vcall is used ONLY when the streambuf genuinely has a wchar override;
// otherwise the wchar base implementation runs -- the char vcall would
// count bytes as wchars.
extern "C" u64 trt_msvcp140_basic_istream_read_w(const trt_msvcp140_env* env, u64 self_va,
                                                  u64 dst_va, i64 count) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 state = kIoGoodbit;
  if (istream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    i64 n = 0;
    if (sb_va) {
      if (env->vcall_sb_xsgetn && sb_has_guest_override(env, sb_va, 8)) {
        n = env->vcall_sb_xsgetn(env->user, sb_va, dst_va, count);
      } else {
        n = trt_msvcp140_streambuf_xsgetn_w(env, sb_va, dst_va, count);
      }
    }
    env->write_i64(env->user, self_va + off.is_chcount, n);
    if (n != count) state |= kIoFailbit | kIoEofbit;
  } else {
    env->write_i64(env->user, self_va + off.is_chcount, 0);
  }
  istream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, state, false);
  return self_va;
}

extern "C" u64 trt_msvcp140_basic_istream_seekg(const trt_msvcp140_env* env, u64 self_va,
                                                i64 offset, i32 dir) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const i32 state = env->read_i32(env->user, bios_va + off.ib_state);
  trt_msvcp140_basic_ios_clear(env, bios_va, state & ~kIoEofbit, false);
  if (istream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    const u64 fpos_va = env->alloc(env->user, 24);
    if (fpos_va) {
      write_fpos_invalid(env, fpos_va);
      if (sb_va && env->vcall_sb_seekoff) {
        env->vcall_sb_seekoff(env->user, sb_va, fpos_va, offset, dir, kModeIn);
      }
      if (fpos_is_invalid(env, fpos_va)) {
        trt_msvcp140_basic_ios_setstate(env, bios_va, kIoFailbit, false);
      }
      env->free_mem(env->user, fpos_va);
    }
  }
  istream_sentry_destroy(env, off, self_va);
  return self_va;
}

extern "C" u64 trt_msvcp140_basic_istream_tellg(const trt_msvcp140_env* env, u64 self_va,
                                                u64 ret_va) {
  if (!env || !ret_va) return ret_va;
  write_fpos_invalid(env, ret_va);
  if (!self_va) return ret_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return ret_va;
  if (istream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (sb_va && env->vcall_sb_seekoff) {
      env->vcall_sb_seekoff(env->user, sb_va, ret_va, 0, kSeekCur, kModeIn);
    }
  }
  istream_sentry_destroy(env, off, self_va);
  return ret_va;
}

// ---- basic_ostream<char> ----------------------------------------------------
// Wine dlls/msvcp90/ios.c (basic_ostream_char_* @ 42c95e676ec8)
extern "C" u64 trt_msvcp140_basic_ostream_ctor(const trt_msvcp140_env* env, u64 self_va,
                                               u64 strbuf_va, bool isstd, bool virt_init) {
  if (!env || !self_va) return self_va;
  u64 base_va = 0;
  if (virt_init) {
    env->write_ptr(env->user, self_va, env->vbtable_ostream);
    base_va = get_basic_ios_va(env, self_va);
    if (base_va) {
      env->write_i32(env->user, base_va - 4, 0);  // vtordisp = 0
      trt_msvcp140_basic_ios_ctor(env, base_va);
    }
  } else {
    base_va = get_basic_ios_va(env, self_va);
  }
  if (base_va) {
    env->write_ptr(env->user, base_va, env->vtable_ostream);
    trt_msvcp140_basic_ios_init(env, base_va, strbuf_va, isstd);
  }
  return self_va;
}

extern "C" u64 trt_msvcp140_basic_ostream_ctor_uninit(const trt_msvcp140_env* env, u64 self_va,
                                                      i32 uninit, bool addstd, bool virt_init) {
  (void)uninit;
  (void)addstd;
  if (!env || !self_va) return self_va;
  u64 base_va = 0;
  if (virt_init) {
    env->write_ptr(env->user, self_va, env->vbtable_ostream);
    base_va = get_basic_ios_va(env, self_va);
    if (base_va) {
      env->write_i32(env->user, base_va - 4, 0);
      trt_msvcp140_basic_ios_ctor(env, base_va);
    }
  } else {
    base_va = get_basic_ios_va(env, self_va);
  }
  if (base_va) env->write_ptr(env->user, base_va, env->vtable_ostream);
  return self_va;
}

extern "C" u64 trt_msvcp140_basic_ostream_flush(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  const i32 state = env->read_i32(env->user, bios_va + off.ib_state);
  if (sb_va && state == kIoGoodbit && env->vcall_sb_sync) {
    if (env->vcall_sb_sync(env->user, sb_va) == -1) {
      trt_msvcp140_basic_ios_setstate(env, bios_va, kIoBadbit, false);
    }
  }
  return self_va;
}

extern "C" void trt_msvcp140_basic_ostream_osfx(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return;
  if (env->read_i32(env->user, bios_va + off.ib_fmtfl) & kFmtUnitbuf) {
    trt_msvcp140_basic_ostream_flush(env, self_va);
  }
}

extern "C" u64 trt_msvcp140_basic_ostream_write(const trt_msvcp140_env* env, u64 self_va,
                                                u64 src_va, i64 count) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const bool ok = ostream_sentry_create(env, off, self_va);
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  i64 written = 0;
  if (ok && sb_va) {
    written = trt_msvcp140_streambuf_sputn(env, sb_va, src_va, count);
  }
  ostream_sentry_destroy(env, off, self_va);
  if (!ok || !sb_va || written != count) {
    trt_msvcp140_basic_ios_setstate(env, bios_va, kIoBadbit, false);
  }
  return self_va;
}

// Wine dlls/msvcp90/ios.c (basic_ostream_wchar_write): same sentry
// discipline as the char write, counts in wchar_t. Dispatches through the
// wchar sputn, which uses a guest xsputn override only when one genuinely
// exists for the wchar streambuf.
extern "C" u64 trt_msvcp140_basic_ostream_write_w(const trt_msvcp140_env* env, u64 self_va,
                                                  u64 src_va, i64 count) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const bool ok = ostream_sentry_create(env, off, self_va);
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  i64 written = 0;
  if (ok && sb_va) {
    written = trt_msvcp140_streambuf_sputn_w(env, sb_va, src_va, count);
  }
  ostream_sentry_destroy(env, off, self_va);
  if (!ok || !sb_va || written != count) {
    trt_msvcp140_basic_ios_setstate(env, bios_va, kIoBadbit, false);
  }
  return self_va;
}

extern "C" u64 trt_msvcp140_basic_ostream_print_double(const trt_msvcp140_env* env, u64 self_va,
                                                       double val) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 err_state = kIoGoodbit;
  if (ostream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!sb_va) {
      err_state = kIoBadbit;
    } else {
      const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
      const i64 raw_prec = env->read_i64(env->user, bios_va + off.ib_prec);
      i64 prec = (raw_prec <= 0 && !(fmtfl & kFmtFixed)) ? 6 : raw_prec;
      if (prec < 0) prec = 6;
      if (prec > 1024) prec = 1024;
      char fmt[12];
      build_double_fmt(fmt, fmtfl);

      char sbuf[128];
      char* dbuf = nullptr;
      const char* out_str = sbuf;
      int len = snprintf(sbuf, sizeof(sbuf), fmt, (int)prec, val);
      if (len >= (int)sizeof(sbuf)) {
        dbuf = (char*)malloc((size_t)len + 1);
        if (dbuf) {
          snprintf(dbuf, (size_t)len + 1, fmt, (int)prec, val);
          out_str = dbuf;
        } else {
          len = (int)sizeof(sbuf) - 1;
        }
      }
      if (len < 0) len = 0;
      err_state = ostream_emit_padded(env, off, bios_va, sb_va, out_str, len, true);
      free(dbuf);
    }
  } else {
    err_state = kIoBadbit;
  }
  ostream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, err_state, false);
  return self_va;
}

extern "C" u64 trt_msvcp140_basic_ostream_print_func_ios_base(const trt_msvcp140_env* env,
                                                                u64 self_va, u64 pfunc_va) {
  if (!env || !self_va) return self_va;
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (bios_va && pfunc_va && env->call_ios_pfunc) {
    env->call_ios_pfunc(env->user, pfunc_va, bios_va);
  }
  return self_va;
}

// ---- basic_iostream<char> ---------------------------------------------------
// Wine dlls/msvcp90/ios.c (basic_iostream_char_ctor @ 42c95e676ec8)
extern "C" u64 trt_msvcp140_basic_iostream_ctor_init(const trt_msvcp140_env* env, u64 self_va,
                                                     u64 strbuf_va, bool noinit, bool virt_init) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 base2_va = self_va + off.iostream_base2;
  u64 base_va = 0;
  if (virt_init) {
    env->write_ptr(env->user, self_va, env->vbtable_iostream1);
    env->write_ptr(env->user, base2_va, env->vbtable_iostream2);
    base_va = get_basic_ios_va(env, self_va);
    if (base_va) {
      env->write_i32(env->user, base_va - 4, 0);
      trt_msvcp140_basic_ios_ctor(env, base_va);
    }
  } else {
    base_va = get_basic_ios_va(env, self_va);
  }
  trt_msvcp140_basic_istream_ctor(env, self_va, strbuf_va, false, noinit, false);
  trt_msvcp140_basic_ostream_ctor_uninit(env, base2_va, 0, false, false);
  if (base_va) env->write_ptr(env->user, base_va, env->vtable_iostream);
  return self_va;
}

extern "C" u64 trt_msvcp140_basic_iostream_ctor(const trt_msvcp140_env* env, u64 self_va,
                                                u64 strbuf_va, bool virt_init) {
  return trt_msvcp140_basic_iostream_ctor_init(env, self_va, strbuf_va, false, virt_init);
}

// ============================================================================
// Wine-port module 3: msvcp120 shared extensions
// ============================================================================

// Wine dlls/msvcp90/exception.c:1079 (MSVCP__uncaught_exception @ 42c95e676ec8)
// Returns 0 (no EH unwind tracking yet; matches pre-existing PE32 behavior).
extern "C" i32 trt_msvcp120_uncaught_exception(void) {
  return 0;
}

// Wine dlls/msvcp90/ios.c (basic_streambuf_char_sgetc/sbumpc/snextc/sgetn @ 42c95e676ec8)
// Note: msvcp120 (_MSVCP_VER>=100) uses 64-bit streamsize (_J) for sgetn.
extern "C" i32 trt_msvcp120_streambuf_sgetc(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return -1;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  return sb_sgetc_inline(env, off, self_va);
}

extern "C" i32 trt_msvcp120_streambuf_sbumpc(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return -1;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  return sb_sbumpc_inline(env, off, self_va);
}

extern "C" i32 trt_msvcp120_streambuf_snextc(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return -1;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  return sb_snextc_inline(env, off, self_va);
}

extern "C" i64 trt_msvcp120_streambuf_sgetn(const trt_msvcp140_env* env, u64 self_va,
                                            u64 dst_va, i64 count) {
  if (!env || !self_va) return 0;
  if (env->vcall_sb_xsgetn) return env->vcall_sb_xsgetn(env->user, self_va, dst_va, count);
  return trt_msvcp140_streambuf_xsgetn(env, self_va, dst_va, count);
}

// Wine dlls/msvcp90/ios.c:5978 (basic_ios_char_widen) & locale.c:1954 @ 42c95e676ec8
extern "C" u8 trt_msvcp120_basic_ios_widen(const trt_msvcp140_env* env, u64 self_va, u8 ch) {
  (void)env;
  (void)self_va;
  return ch;
}

// Wine dlls/msvcp90/ios.c:8284 (basic_istream_char_vbase_dtor @ 42c95e676ec8)
extern "C" void trt_msvcp120_basic_istream_vbase_dtor(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (bios_va) trt_msvcp140_basic_ios_dtor(env, bios_va);
}

// Wine dlls/msvcp90/ios.c:8320 (basic_istream_char__Ipfx @ 42c95e676ec8)
extern "C" bool trt_msvcp120_basic_istream_ipfx(const trt_msvcp140_env* env, u64 self_va,
                                                bool noskip) {
  if (!env || !self_va) return false;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return false;

  if (env->read_i32(env->user, bios_va + off.ib_state) == kIoGoodbit) {
    const u64 tie_va = env->read_ptr(env->user, bios_va + off.bios_stream);
    if (tie_va) trt_msvcp140_basic_ostream_flush(env, tie_va);

    const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
    if (!noskip && (fmtfl & kFmtSkipws)) {
      const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
      if (sb_va) {
        for (i32 ch = sb_sgetc_inline(env, off, sb_va);;
             ch = sb_snextc_inline(env, off, sb_va)) {
          if (ch == -1) {
            trt_msvcp140_basic_ios_setstate(env, bios_va, kIoEofbit, false);
            break;
          }
          if (!(ch == ' ' || (ch >= '\t' && ch <= '\r'))) break;
        }
      }
    }
  }

  if (env->read_i32(env->user, bios_va + off.ib_state) != kIoGoodbit) {
    trt_msvcp140_basic_ios_setstate(env, bios_va, kIoFailbit, false);
    return false;
  }
  return true;
}

// Wine dlls/msvcp90/ios.c:8404 (basic_istream_char_get @ 42c95e676ec8)
extern "C" i32 trt_msvcp120_basic_istream_get(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return -1;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return -1;
  env->write_i64(env->user, self_va + off.is_chcount, 0);
  if (!istream_sentry_create(env, off, self_va, true)) {
    istream_sentry_destroy(env, off, self_va);
    return -1;
  }
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  const i32 ret = sb_va ? sb_sbumpc_inline(env, off, sb_va) : -1;
  istream_sentry_destroy(env, off, self_va);
  if (ret == -1) {
    trt_msvcp140_basic_ios_setstate(env, bios_va, kIoEofbit | kIoFailbit, false);
  } else {
    env->write_i64(env->user, self_va + off.is_chcount, 1);
  }
  return ret;
}

namespace {

// Wine dlls/msvcp90/locale.c:6946, 7313, 7367 (_Getffld / do_get_double / do_get_float
// @ 42c95e676ec8): shared C-locale floating-point reader for operator>>(float&/double&).
template <typename T>
u64 istream_read_real(const trt_msvcp140_env* env, u64 self_va, u64 dst_va) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 state = kIoGoodbit;

  if (istream_sentry_create(env, off, self_va, false)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!sb_va) {
      state = kIoFailbit | kIoEofbit;
    } else {
      char buf[64];
      size_t pos = 0;
      i32 ch = sb_sgetc_inline(env, off, sb_va);
      if (ch == '+' || ch == '-') {
        if (pos + 1 < sizeof(buf)) buf[pos++] = (char)ch;
        ch = sb_snextc_inline(env, off, sb_va);
      }
      bool got_digit = false;
      while (ch >= '0' && ch <= '9') {
        got_digit = true;
        if (pos + 1 < sizeof(buf)) buf[pos++] = (char)ch;
        ch = sb_snextc_inline(env, off, sb_va);
      }
      if (ch == '.') {
        if (pos + 1 < sizeof(buf)) buf[pos++] = '.';
        ch = sb_snextc_inline(env, off, sb_va);
        while (ch >= '0' && ch <= '9') {
          got_digit = true;
          if (pos + 1 < sizeof(buf)) buf[pos++] = (char)ch;
          ch = sb_snextc_inline(env, off, sb_va);
        }
      }
      bool bad_exp = false;
      if (got_digit && (ch == 'e' || ch == 'E')) {
        if (pos + 1 < sizeof(buf)) buf[pos++] = (char)ch;
        ch = sb_snextc_inline(env, off, sb_va);
        if (ch == '+' || ch == '-') {
          if (pos + 1 < sizeof(buf)) buf[pos++] = (char)ch;
          ch = sb_snextc_inline(env, off, sb_va);
        }
        bool exp_digits = false;
        while (ch >= '0' && ch <= '9') {
          exp_digits = true;
          if (pos + 1 < sizeof(buf)) buf[pos++] = (char)ch;
          ch = sb_snextc_inline(env, off, sb_va);
        }
        if (!exp_digits) bad_exp = true;
      }
      if (ch == -1) state |= kIoEofbit;

      buf[pos] = '\0';
      if (!got_digit || bad_exp) {
        state |= kIoFailbit;
      } else {
        errno = 0;
        char* endp = nullptr;
        if (sizeof(T) == 4) {
          const float v = c_strtof(buf, &endp);
          if (endp != buf && !(errno == ERANGE && (v == HUGE_VALF || v == -HUGE_VALF))) {
            i32 bits = 0;
            memcpy(&bits, &v, 4);
            if (dst_va) env->write_i32(env->user, dst_va, bits);
          } else {
            state |= kIoFailbit;
          }
        } else {
          const double v = c_strtod(buf, &endp);
          if (endp != buf && !(errno == ERANGE && (v == HUGE_VAL || v == -HUGE_VAL))) {
            i64 bits = 0;
            memcpy(&bits, &v, 8);
            if (dst_va) env->write_i64(env->user, dst_va, bits);
          } else {
            state |= kIoFailbit;
          }
        }
      }
    }
  }
  istream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, state, false);
  return self_va;
}

}  // namespace

extern "C" u64 trt_msvcp120_basic_istream_read_float(const trt_msvcp140_env* env, u64 self_va,
                                                     u64 dst_va) {
  return istream_read_real<float>(env, self_va, dst_va);
}

extern "C" u64 trt_msvcp120_basic_istream_read_double(const trt_msvcp140_env* env, u64 self_va,
                                                      u64 dst_va) {
  return istream_read_real<double>(env, self_va, dst_va);
}

// Wine dlls/msvcp90/ios.c:8404-8426 (basic_istream_char_read_uint @ 42c95e676ec8)
// + locale.c:7582-7608, 7460-7487 (num_get_char_do_get_uint -> do_get_ulong)
// + locale.c:7381-7490 (num_get_char__Getifld). Parses with the stream's
// basefield (dec by default, oct for oct, hex for hex or a 0x prefix), accepts
// a leading sign, and raises failbit on "no digits" or 32-bit overflow, exactly
// as _Stoulx does for a 32-bit unsigned long.
extern "C" u64 trt_msvcp120_basic_istream_read_uint(const trt_msvcp140_env* env, u64 self_va,
                                                    u64 dst_va) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 state = kIoGoodbit;

  if (istream_sentry_create(env, off, self_va, false)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!sb_va) {
      state = kIoFailbit | kIoEofbit;
    } else {
      const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
      const i32 basefield = fmtfl & kFmtBasefield;
      int base = (basefield == kFmtOct) ? 8 : (basefield == kFmtHex) ? 16 : 10;
      bool base_unspecified = (basefield == 0);
      if (base_unspecified) base = 10;

      char digs[25];
      size_t ndig = 0;
      bool neg = false, have_sign = false, error = true, found_zero = false, dest_empty = true;
      i32 ch = sb_sgetc_inline(env, off, sb_va);
      if (ch == '+' || ch == '-') {
        neg = (ch == '-');
        have_sign = true;
        ch = sb_snextc_inline(env, off, sb_va);
      }
      if (ch == '0') {
        found_zero = true;
        ch = sb_snextc_inline(env, off, sb_va);
        if (ch == 'x' || ch == 'X') {
          if (base_unspecified || basefield == kFmtHex) {
            found_zero = false;
            ch = sb_snextc_inline(env, off, sb_va);
            base = 16;
          } else {
            base = 10;
          }
        } else if (base_unspecified) {
          base = 8;
        }
      }
      for (; ch != -1; ch = sb_snextc_inline(env, off, sb_va)) {
        if (int_digit_val(ch, base) < 0) break;
        error = false;
        if (dest_empty && ch == '0') {
          found_zero = true;
          continue;
        }
        dest_empty = false;
        if (ndig + 1 < sizeof(digs)) digs[ndig++] = (char)ch;
      }
      if (ch == -1) state |= kIoEofbit;

      if (error && !found_zero) {
        state |= kIoFailbit;
      } else {
        if (error) {
          digs[0] = '0';
          ndig = 1;
        } else if (dest_empty) {
          digs[0] = '0';
          ndig = 1;
        }
        u64 mag = 0;
        bool overflow = false;
        for (size_t i = 0; i < ndig; ++i) {
          const u64 d = (u64)int_digit_val((u8)digs[i], base);
          if (mag > (0xffffffffULL - d) / (u64)base) {
            overflow = true;
            break;
          }
          mag = mag * (u64)base + d;
        }
        if (overflow || (neg && mag > 0xffffffffULL)) {
          state |= kIoFailbit;
        } else {
          const u32 v = neg ? (u32)(0u - (u32)mag) : (u32)mag;
          if (dst_va) env->write_i32(env->user, dst_va, (i32)v);
        }
      }
      (void)have_sign;
    }
  }
  istream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, state, false);
  return self_va;
}

// basic_istream<char>::operator>>(int&): the signed twin of
// trt_msvcp120_basic_istream_read_uint above. Same sentry, sign, basefield
// and digit parsing (Wine dlls/msvcp90/locale.c _Getifld / num_get), but
// the magnitude is range-checked to a signed 32-bit int: at most 2^31
// for a negative value (-2147483648) and 2^31-1 for a positive one.
// Overflow sets failbit (and leaves the destination untouched), exactly
// as the unsigned reader does.
extern "C" u64 trt_msvcp120_basic_istream_read_int(const trt_msvcp140_env* env, u64 self_va,
                                                    u64 dst_va) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 state = kIoGoodbit;

  if (istream_sentry_create(env, off, self_va, false)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!sb_va) {
      state = kIoFailbit | kIoEofbit;
    } else {
      const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
      const i32 basefield = fmtfl & kFmtBasefield;
      int base = (basefield == kFmtOct) ? 8 : (basefield == kFmtHex) ? 16 : 10;
      bool base_unspecified = (basefield == 0);
      if (base_unspecified) base = 10;

      char digs[25];
      size_t ndig = 0;
      bool neg = false, have_sign = false, error = true, found_zero = false, dest_empty = true;
      i32 ch = sb_sgetc_inline(env, off, sb_va);
      if (ch == '+' || ch == '-') {
        neg = (ch == '-');
        have_sign = true;
        ch = sb_snextc_inline(env, off, sb_va);
      }
      if (ch == '0') {
        found_zero = true;
        ch = sb_snextc_inline(env, off, sb_va);
        if (ch == 'x' || ch == 'X') {
          if (base_unspecified || basefield == kFmtHex) {
            found_zero = false;
            ch = sb_snextc_inline(env, off, sb_va);
            base = 16;
          } else {
            base = 10;
          }
        } else if (base_unspecified) {
          base = 8;
        }
      }
      for (; ch != -1; ch = sb_snextc_inline(env, off, sb_va)) {
        if (int_digit_val(ch, base) < 0) break;
        error = false;
        if (dest_empty && ch == '0') {
          found_zero = true;
          continue;
        }
        dest_empty = false;
        if (ndig + 1 < sizeof(digs)) digs[ndig++] = (char)ch;
      }
      if (ch == -1) state |= kIoEofbit;

      if (error && !found_zero) {
        state |= kIoFailbit;
      } else {
        if (error) {
          digs[0] = '0';
          ndig = 1;
        } else if (dest_empty) {
          digs[0] = '0';
          ndig = 1;
        }
        u64 mag = 0;
        bool overflow = false;
        for (size_t i = 0; i < ndig; ++i) {
          const u64 d = (u64)int_digit_val((u8)digs[i], base);
          if (mag > (0x80000000ULL - d) / (u64)base) {
            overflow = true;
            break;
          }
          mag = mag * (u64)base + d;
        }
        const u64 limit = neg ? 0x80000000ULL : 0x7fffffffULL;
        if (overflow || mag > limit) {
          state |= kIoFailbit;
        } else {
          const i32 v = neg ? (i32)(-(i64)mag) : (i32)mag;
          if (dst_va) env->write_i32(env->user, dst_va, v);
        }
      }
      (void)have_sign;
    }
  }
  istream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, state, false);
  return self_va;
}

// Wine dlls/msvcp90/ios.c:6503 (basic_ostream_char_put @ 42c95e676ec8)
extern "C" u64 trt_msvcp120_basic_ostream_put(const trt_msvcp140_env* env, u64 self_va, u8 ch) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const bool ok = ostream_sentry_create(env, off, self_va);
  const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
  const i32 rc = (ok && sb_va) ? trt_msvcp140_streambuf_sputc(env, sb_va, (i32)ch) : -1;
  ostream_sentry_destroy(env, off, self_va);
  if (rc == -1) trt_msvcp140_basic_ios_setstate(env, bios_va, kIoBadbit, false);
  return self_va;
}

// Wine dlls/msvcp90/ios.c:6567 (basic_ostream_char_tellp @ 42c95e676ec8)
// Note: fpos<int> layout { i64 off; i64 pos; i32 state; u32 pad; } == 24 bytes.
extern "C" u64 trt_msvcp120_basic_ostream_tellp(const trt_msvcp140_env* env, u64 self_va,
                                                u64 ret_va) {
  if (!env || !ret_va) return ret_va;
  write_fpos_invalid(env, ret_va);
  if (!self_va) return ret_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return ret_va;
  const i32 state = env->read_i32(env->user, bios_va + off.ib_state);
  if (!(state & (kIoFailbit | kIoBadbit))) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (sb_va && env->vcall_sb_seekoff) {
      env->vcall_sb_seekoff(env->user, sb_va, ret_va, 0, kSeekCur, kModeOut);
    }
  }
  return ret_va;
}

// Wine dlls/msvcp90/ios.c:6638,6692 & locale.c (num_put_char_do_put_ulong @ 42c95e676ec8)
extern "C" u64 trt_msvcp120_basic_ostream_print_ulong(const trt_msvcp140_env* env, u64 self_va,
                                                      u32 val) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 err_state = kIoGoodbit;
  if (ostream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!sb_va) {
      err_state = kIoBadbit;
    } else {
      const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
      const i32 base = fmtfl & kFmtBasefield;
      const char* fmt = "%u";
      if (base == kFmtHex) {
        if (fmtfl & kFmtShowbase) fmt = (fmtfl & kFmtUppercase) ? "%#X" : "%#x";
        else fmt = (fmtfl & kFmtUppercase) ? "%X" : "%x";
      } else if (base == kFmtOct) {
        fmt = (fmtfl & kFmtShowbase) ? "%#o" : "%o";
      }
      char tmp[48];
      int len = snprintf(tmp, sizeof(tmp), fmt, (unsigned int)val);
      if (len < 0) len = 0;
      err_state = ostream_emit_padded(env, off, bios_va, sb_va, tmp, len, true);
    }
  } else {
    err_state = kIoBadbit;
  }
  ostream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, err_state, false);
  return self_va;
}

// run53 (Spider-Man): basic_ostream::operator<<(unsigned __int64). Mirrors
// trt_msvcp120_basic_ostream_print_ulong above with 64-bit formats; the
// width/padding path (ostream_emit_padded) is shared, so setw() applies.
extern "C" u64 trt_msvcp120_basic_ostream_print_ulonglong(const trt_msvcp140_env* env, u64 self_va,
                                                          u64 val) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 err_state = kIoGoodbit;
  if (ostream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!sb_va) {
      err_state = kIoBadbit;
    } else {
      const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
      const i32 base = fmtfl & kFmtBasefield;
      const char* fmt = "%llu";
      if (base == kFmtHex) {
        if (fmtfl & kFmtShowbase) fmt = (fmtfl & kFmtUppercase) ? "%#llX" : "%#llx";
        else fmt = (fmtfl & kFmtUppercase) ? "%llX" : "%llx";
      } else if (base == kFmtOct) {
        fmt = (fmtfl & kFmtShowbase) ? "%#llo" : "%llo";
      }
      char tmp[48];
      int len = snprintf(tmp, sizeof(tmp), fmt, (unsigned long long)val);
      if (len < 0) len = 0;
      err_state = ostream_emit_padded(env, off, bios_va, sb_va, tmp, len, true);
    }
  } else {
    err_state = kIoBadbit;
  }
  ostream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, err_state, false);
  return self_va;
}

// Wine dlls/msvcp90/ios.c:6898 & locale.c:8436 (num_put_char_do_put_bool @ 42c95e676ec8)
extern "C" u64 trt_msvcp120_basic_ostream_print_bool(const trt_msvcp140_env* env, u64 self_va,
                                                     bool val) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
  if (!(fmtfl & kFmtBoolalpha)) {
    return trt_msvcp120_basic_ostream_print_ulong(env, self_va, val ? 1u : 0u);
  }
  i32 err_state = kIoGoodbit;
  if (ostream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!sb_va) {
      err_state = kIoBadbit;
    } else {
      const char* s = val ? "true" : "false";
      err_state = ostream_emit_padded(env, off, bios_va, sb_va, s, (int)strlen(s), false);
    }
  } else {
    err_state = kIoBadbit;
  }
  ostream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, err_state, false);
  return self_va;
}

namespace {

// Wine dlls/msvcp90/locale.c:8066-8088 (num_put_char__Ifmt @ 42c95e676ec8):
// build "%[+][#]<size>o|x|X|d" from the ios_base fmtflags.
void build_int_fmt(char fmt[12], const char* size, i32 fmtfl) {
  const char* spec = size;
  char* p = fmt;
  *p++ = '%';
  if (fmtfl & kFmtShowpos) *p++ = '+';
  if (fmtfl & kFmtShowbase) *p++ = '#';
  while (*spec) *p++ = *spec++;
  const i32 base = fmtfl & kFmtBasefield;
  if (base == kFmtOct) {
    *p++ = 'o';
  } else if (base == kFmtHex) {
    *p++ = (fmtfl & kFmtUppercase) ? 'X' : 'x';
  } else {
    *p++ = 'd';
  }
  *p = '\0';
}

// Wine dlls/msvcp90/locale.c (num_put_char__Iput @ 42c95e676ec8): padding,
// fill and internal adjust are shared with the float printer.
u64 ostream_print_signed_common(const trt_msvcp140_env* env, u64 self_va, const char* fmt,
                               bool wide, i64 val) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 err_state = kIoGoodbit;
  if (ostream_sentry_create(env, off, self_va)) {
    const u64 sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!sb_va) {
      err_state = kIoBadbit;
    } else {
      char tmp[48];
      int len = wide ? snprintf(tmp, sizeof(tmp), fmt, (long long)val)
                     : snprintf(tmp, sizeof(tmp), fmt, (int)val);
      if (len < 0) len = 0;
      err_state = ostream_emit_padded(env, off, bios_va, sb_va, tmp, len, true);
    }
  } else {
    err_state = kIoBadbit;
  }
  ostream_sentry_destroy(env, off, self_va);
  trt_msvcp140_basic_ios_setstate(env, bios_va, err_state, false);
  return self_va;
}

}  // namespace

// Wine dlls/msvcp90/ios.c:8156-8168 & locale.c:8143-8170
// (basic_ostream_char_print_int / num_put_char_do_put_long @ 42c95e676ec8)
extern "C" u64 trt_msvcp120_basic_ostream_print_long(const trt_msvcp140_env* env, u64 self_va,
                                                     i32 val) {
  if (!env || !self_va) return self_va;
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  char fmt[12];
  build_int_fmt(fmt, "", env->read_i32(env->user, bios_va + off.ib_fmtfl));
  return ostream_print_signed_common(env, self_va, fmt, false, val);
}

// Wine dlls/msvcp90/ios.c:8352-8364 & locale.c:8348-8362
// (basic_ostream_char_print_int64 / num_put_char_do_put_int64 @ 42c95e676ec8)
extern "C" u64 trt_msvcp120_basic_ostream_print_int64(const trt_msvcp140_env* env, u64 self_va,
                                                      i64 val) {
  if (!env || !self_va) return self_va;
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  char fmt[12];
  build_int_fmt(fmt, "ll", env->read_i32(env->user, bios_va + off.ib_fmtfl));
  return ostream_print_signed_common(env, self_va, fmt, true, val);
}

// Wine dlls/msvcp90/ios.c:6494 (basic_ostream_char_print_streambuf @ 42c95e676ec8):
// copy every remaining character of `src_sb_va` into this stream.
extern "C" u64 trt_msvcp120_basic_ostream_print_streambuf(const trt_msvcp140_env* env, u64 self_va,
                                                          u64 src_sb_va) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 bios_va = get_basic_ios_va(env, self_va);
  if (!bios_va) return self_va;
  i32 state = kIoBadbit;
  if (src_sb_va && ostream_sentry_create(env, off, self_va)) {
    const u64 dst_sb_va = env->read_ptr(env->user, bios_va + off.bios_strbuf);
    if (!dst_sb_va) {
      state = kIoBadbit;
    } else {
      for (i32 ch = sb_sgetc_inline(env, off, src_sb_va); ch != -1;
           ch = sb_snextc_inline(env, off, src_sb_va)) {
        state = kIoGoodbit;
        if (trt_msvcp140_streambuf_sputc(env, dst_sb_va, ch) == -1) {
          state = kIoBadbit;
          break;
        }
      }
    }
  }
  ostream_sentry_destroy(env, off, self_va);
  env->write_i64(env->user, bios_va + off.ib_wide, 0);
  trt_msvcp140_basic_ios_setstate(env, bios_va, state, false);
  return self_va;
}

// Wine dlls/msvcp90/ios.c:7089 (basic_ostream_char_print_func @ 42c95e676ec8)
extern "C" u64 trt_msvcp120_basic_ostream_print_func_ostream(const trt_msvcp140_env* env,
                                                             u64 self_va, u64 pfunc_va) {
  if (!env || !self_va) return self_va;
  if (pfunc_va && env->call_ios_pfunc) {
    env->call_ios_pfunc(env->user, pfunc_va, self_va);
  }
  return self_va;
}

extern "C" void trt_msvcp120_init_std_ostream(const trt_msvcp140_env* env, u64 ostr_va, u64 sb_va,
                                              u64 sb_vtable_va, u64 tie_va, bool unitbuf) {
  if (!env || !ostr_va || !sb_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  trt_msvcp140_streambuf_ctor(env, sb_va);
  if (sb_vtable_va) env->write_ptr(env->user, sb_va, sb_vtable_va);
  trt_msvcp140_basic_ostream_ctor(env, ostr_va, sb_va, true, true);
  const u64 bios_va = get_basic_ios_va(env, ostr_va);
  if (bios_va) {
    if (unitbuf) {
      const i32 fmtfl = env->read_i32(env->user, bios_va + off.ib_fmtfl);
      env->write_i32(env->user, bios_va + off.ib_fmtfl, fmtfl | kFmtUnitbuf);
    }
    if (tie_va) env->write_ptr(env->user, bios_va + off.bios_stream, tie_va);
  }
}

// _Yarn<char>::operator=(const char*)
// Note: NOT exported in Wine msvcp90.spec at 42c95e676ec8; implemented to match
// the MSVC ABI (_Yarn<char> = { char* str; char null_str; }, cf. Wine string.c:1633).
extern "C" u64 trt_msvcp120_yarn_assign_cstr(const trt_msvcp140_env* env, u64 self_va,
                                             u64 str_va) {
  if (!env || !self_va) return self_va;
  const u64 cur_va = env->read_ptr(env->user, self_va);
  if (cur_va != str_va) {
    if (cur_va) {
      env->free_mem(env->user, cur_va);
      env->write_ptr(env->user, self_va, 0);
    }
    if (str_va) {
      size_t len = 0;
      while (len < (1u << 20) && env->read_u8(env->user, str_va + (u64)len) != 0) ++len;
      const u64 copy_va = env->alloc(env->user, len + 1);
      if (copy_va) {
        for (size_t i = 0; i < len; ++i)
          env->write_u8(env->user, copy_va + (u64)i, env->read_u8(env->user, str_va + (u64)i));
        env->write_u8(env->user, copy_va + (u64)len, 0);
        env->write_ptr(env->user, self_va, copy_va);
      }
    }
  }
  return self_va;
}

// Wine dlls/msvcp90/locale.c (_Incref / _Decref / _Locimp @ 42c95e676ec8)
// Note: ?_New_Locimp@_Locimp@locale@std@@CAPAV123@ABV123@@Z has no Wine msvcp90.spec
// export; layout & cloning match MSVC ABI (cf. Wine locale.c:90, 12085, 12164).
extern "C" void trt_msvcp120_locale_facet_incref(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const i32 r = env->read_i32(env->user, self_va + off.facet_refs);
  env->write_i32(env->user, self_va + off.facet_refs, r + 1);
}

extern "C" u64 trt_msvcp120_locale_facet_decref(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u32 r = (u32)env->read_i32(env->user, self_va + off.facet_refs);
  if (r > 0) {
    const u32 nr = r - 1u;
    env->write_i32(env->user, self_va + off.facet_refs, (i32)nr);
    if (nr == 0) return self_va;
  }
  return 0;
}

static inline void facet_incref_dispatch(const trt_msvcp140_env* env, u64 facet_va) {
  if (!facet_va) return;
  if (env->vcall_facet_incref) env->vcall_facet_incref(env->user, facet_va);
  else trt_msvcp120_locale_facet_incref(env, facet_va);
}

static inline void facet_decref_destroy(const trt_msvcp140_env* env, u64 facet_va) {
  if (!facet_va) return;
  const u64 doomed = env->vcall_facet_decref
                         ? env->vcall_facet_decref(env->user, facet_va)
                         : trt_msvcp120_locale_facet_decref(env, facet_va);
  if (doomed) {
    if (env->vcall_facet_dtor) env->vcall_facet_dtor(env->user, doomed);
    else env->free_mem(env->user, doomed);
  }
}

extern "C" u64 trt_msvcp120_locimp_new_copy(const trt_msvcp140_env* env, u64 copy_va) {
  if (!env) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 obj_va = env->alloc(env->user, off.locimp_size);
  if (!obj_va) return 0;
  for (u32 i = 0; i < off.locimp_size; ++i) env->write_u8(env->user, obj_va + i, 0);

  if (env->mtx_lock) env->mtx_lock(env->user, kLocaleLockKey);
  env->write_ptr(env->user, obj_va, env->vtable_locimp);
  env->write_i32(env->user, obj_va + off.facet_refs, 1);

  if (copy_va) {
    env->write_i32(env->user, obj_va + off.locimp_catmask,
                   env->read_i32(env->user, copy_va + off.locimp_catmask));
    env->write_u8(env->user, obj_va + off.locimp_transparent,
                  env->read_u8(env->user, copy_va + off.locimp_transparent));
    const u64 src_vec = env->read_ptr(env->user, copy_va + off.locimp_facetvec);
    const u64 cnt = env->read_ptr(env->user, copy_va + off.locimp_facet_cnt);
    if (src_vec && cnt > 0 && cnt <= 4096) {
      const u64 dst_vec = env->alloc(env->user, (size_t)cnt * env->ptr_size);
      if (dst_vec) {
        for (u64 i = 0; i < cnt; ++i) {
          const u64 f = env->read_ptr(env->user, src_vec + i * env->ptr_size);
          env->write_ptr(env->user, dst_vec + i * env->ptr_size, f);
          if (f) facet_incref_dispatch(env, f);
        }
        env->write_ptr(env->user, obj_va + off.locimp_facetvec, dst_vec);
        env->write_ptr(env->user, obj_va + off.locimp_facet_cnt, cnt);
      }
    }
    const u64 name_ptr = env->read_ptr(env->user, copy_va + off.locimp_name);
    trt_msvcp120_yarn_assign_cstr(env, obj_va + off.locimp_name, name_ptr);
  }
  if (env->mtx_unlock) env->mtx_unlock(env->user, kLocaleLockKey);
  return obj_va;
}

extern "C" void trt_msvcp120_locimp_dtor(const trt_msvcp140_env* env, u64 self_va) {
  if (!env || !self_va) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  const u64 vec = env->read_ptr(env->user, self_va + off.locimp_facetvec);
  const u64 cnt = env->read_ptr(env->user, self_va + off.locimp_facet_cnt);
  if (vec) {
    for (u64 i = 0; i < cnt && i < 4096; ++i) {
      const u64 f = env->read_ptr(env->user, vec + i * env->ptr_size);
      if (f) facet_decref_destroy(env, f);
    }
    env->free_mem(env->user, vec);
    env->write_ptr(env->user, self_va + off.locimp_facetvec, 0);
    env->write_ptr(env->user, self_va + off.locimp_facet_cnt, 0);
  }
  trt_msvcp120_yarn_assign_cstr(env, self_va + off.locimp_name, 0);
}

// Wine dlls/msvcp90/locale.c:12188 (locale__Locimp__Locimp_Addfac @ 42c95e676ec8)
extern "C" void trt_msvcp120_locimp_addfac(const trt_msvcp140_env* env, u64 locimp_va,
                                           u64 facet_va, u64 id) {
  if (!env || !locimp_va || id > 4096) return;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  if (env->mtx_lock) env->mtx_lock(env->user, kLocaleLockKey);

  u64 vec = env->read_ptr(env->user, locimp_va + off.locimp_facetvec);
  u64 cnt = env->read_ptr(env->user, locimp_va + off.locimp_facet_cnt);
  if (id >= cnt) {
    u64 new_cnt = id + 1;
    if (new_cnt < 40) new_cnt = 40;
    const u64 new_vec = env->alloc(env->user, (size_t)new_cnt * env->ptr_size);
    if (!new_vec) {
      if (env->mtx_unlock) env->mtx_unlock(env->user, kLocaleLockKey);
      return;
    }
    for (u64 i = 0; i < new_cnt; ++i) {
      const u64 old_f = (vec && i < cnt) ? env->read_ptr(env->user, vec + i * env->ptr_size) : 0;
      env->write_ptr(env->user, new_vec + i * env->ptr_size, old_f);
    }
    if (vec) env->free_mem(env->user, vec);
    env->write_ptr(env->user, locimp_va + off.locimp_facetvec, new_vec);
    env->write_ptr(env->user, locimp_va + off.locimp_facet_cnt, new_cnt);
    vec = new_vec;
  }

  const u64 slot_va = vec + id * env->ptr_size;
  const u64 old_facet = env->read_ptr(env->user, slot_va);
  if (old_facet) facet_decref_destroy(env, old_facet);
  env->write_ptr(env->user, slot_va, facet_va);
  if (facet_va) facet_incref_dispatch(env, facet_va);

  if (env->mtx_unlock) env->mtx_unlock(env->user, kLocaleLockKey);
}

// ---- codecvt<wchar_t, char, int> -------------------------------------------
// Wine dlls/msvcp90/locale.c:3507-3902 (_Getcat, ctor, dtor, do_in/in, do_out/out
// @ 42c95e676ec8). Note: guest wchar_t is UTF-16 (2 bytes), never host wchar_t.
static void codecvt_wchar_init_cvtvec(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                                      u64 self_va, const char* loc_name) {
  for (u32 i = 0; i < 44; ++i) env->write_u8(env->user, self_va + off.codecvt_cvt + i, 0);
  const bool utf8 = str_ends_utf8_ci(loc_name);
  env->write_i32(env->user, self_va + off.codecvt_cvt + 0, utf8 ? 65001 : 0);  // cvt.page
  env->write_i32(env->user, self_va + off.codecvt_cvt + 4, utf8 ? 4 : 1);      // cvt.mb_max
}

extern "C" u64 trt_msvcp120_codecvt_wchar_ctor(const trt_msvcp140_env* env, u64 self_va, u64 refs) {
  if (!env || !self_va) return self_va;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  env->write_ptr(env->user, self_va, env->vtable_codecvt_wchar);
  env->write_i32(env->user, self_va + off.facet_refs, (i32)refs);
  codecvt_wchar_init_cvtvec(env, off, self_va, "C");
  return self_va;
}

extern "C" void trt_msvcp120_codecvt_wchar_dtor(const trt_msvcp140_env* env, u64 self_va) {
  (void)env;
  (void)self_va;
}

extern "C" u64 trt_msvcp120_codecvt_wchar_getcat(const trt_msvcp140_env* env, u64 pfacet_va,
                                                 u64 loc_va) {
  if (!env) return (u64)kLcCtype;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  if (pfacet_va && env->read_ptr(env->user, pfacet_va) == 0) {
    char loc_name[128] = "C";
    if (loc_va) {
      const u64 locimp_va = env->read_ptr(env->user, loc_va + off.loc_ptr_off);
      if (locimp_va) {
        const u64 str_va = env->read_ptr(env->user, locimp_va + off.locimp_name);
        if (str_va) {
          size_t n = 0;
          for (; n + 1 < sizeof(loc_name); ++n) {
            const u8 c = env->read_u8(env->user, str_va + (u64)n);
            if (!c) break;
            loc_name[n] = (char)c;
          }
          loc_name[n] = '\0';
        }
      }
    }
    const u64 obj_va = env->alloc(env->user, off.codecvt_size);
    if (obj_va) {
      env->write_ptr(env->user, obj_va, env->vtable_codecvt_wchar);
      env->write_i32(env->user, obj_va + off.facet_refs, 0);
      codecvt_wchar_init_cvtvec(env, off, obj_va, loc_name);
      env->write_ptr(env->user, pfacet_va, obj_va);
    }
  }
  return (u64)kLcCtype;
}

extern "C" i32 trt_msvcp120_codecvt_wchar_do_in(const trt_msvcp140_env* env, u64 self_va,
                                                u64 state_va, u64 from_va, u64 from_end_va,
                                                u64 from_next_va, u64 to_va, u64 to_end_va,
                                                u64 to_next_va) {
  if (!env) return kCodecvtError;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  u64 cur_in = from_va;
  u64 cur_out = to_va;
  const i32 page = self_va ? env->read_i32(env->user, self_va + off.codecvt_cvt) : 0;
  i32 res = kCodecvtOk;

  if (page == 65001) {
    while (cur_in < from_end_va && cur_out + 2 <= to_end_va) {
      const u8 b0 = env->read_u8(env->user, cur_in);
      if (b0 < 0x80u) {
        write_u16_safe(env, cur_out, (u16)b0);
        cur_in += 1;
        cur_out += 2;
      } else if ((b0 & 0xE0u) == 0xC0u) {
        if (b0 < 0xC2u) { res = kCodecvtError; break; }
        if (from_end_va - cur_in < 2) { res = kCodecvtPartial; break; }
        const u8 b1 = env->read_u8(env->user, cur_in + 1);
        if ((b1 & 0xC0u) != 0x80u) { res = kCodecvtError; break; }
        write_u16_safe(env, cur_out, (u16)(((u32)(b0 & 0x1Fu) << 6) | (b1 & 0x3Fu)));
        cur_in += 2;
        cur_out += 2;
      } else if ((b0 & 0xF0u) == 0xE0u) {
        if (from_end_va - cur_in < 3) { res = kCodecvtPartial; break; }
        const u8 b1 = env->read_u8(env->user, cur_in + 1);
        const u8 b2 = env->read_u8(env->user, cur_in + 2);
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) { res = kCodecvtError; break; }
        const u32 cp = ((u32)(b0 & 0x0Fu) << 12) | ((u32)(b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) { res = kCodecvtError; break; }
        write_u16_safe(env, cur_out, (u16)cp);
        cur_in += 3;
        cur_out += 2;
      } else if ((b0 & 0xF8u) == 0xF0u) {
        if (from_end_va - cur_in < 4) { res = kCodecvtPartial; break; }
        if (to_end_va - cur_out < 4) { res = kCodecvtPartial; break; }
        const u8 b1 = env->read_u8(env->user, cur_in + 1);
        const u8 b2 = env->read_u8(env->user, cur_in + 2);
        const u8 b3 = env->read_u8(env->user, cur_in + 3);
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
          res = kCodecvtError;
          break;
        }
        const u32 cp = ((u32)(b0 & 0x07u) << 18) | ((u32)(b1 & 0x3Fu) << 12) |
                       ((u32)(b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) { res = kCodecvtError; break; }
        const u32 adj = cp - 0x10000u;
        write_u16_safe(env, cur_out, (u16)(0xD800u + (adj >> 10)));
        write_u16_safe(env, cur_out + 2, (u16)(0xDC00u + (adj & 0x3FFu)));
        cur_in += 4;
        cur_out += 4;
      } else {
        res = kCodecvtError;
        break;
      }
    }
  } else {
    while (cur_in < from_end_va && cur_out + 2 <= to_end_va) {
      write_u16_safe(env, cur_out, (u16)env->read_u8(env->user, cur_in));
      cur_in += 1;
      cur_out += 2;
    }
  }
  if (state_va && res == kCodecvtOk) env->write_i32(env->user, state_va, 0);
  if (from_next_va) env->write_ptr(env->user, from_next_va, cur_in);
  if (to_next_va) env->write_ptr(env->user, to_next_va, cur_out);
  return res;
}

extern "C" i32 trt_msvcp120_codecvt_wchar_do_out(const trt_msvcp140_env* env, u64 self_va,
                                                 u64 state_va, u64 from_va, u64 from_end_va,
                                                 u64 from_next_va, u64 to_va, u64 to_end_va,
                                                 u64 to_next_va) {
  if (!env) return kCodecvtError;
  const msvcp140_abi_offsets off = get_abi_offsets_env(env);
  u64 cur_in = from_va;
  u64 cur_out = to_va;
  const i32 page = self_va ? env->read_i32(env->user, self_va + off.codecvt_cvt) : 0;
  i32 res = kCodecvtOk;

  if (page == 65001) {
    while (cur_in + 2 <= from_end_va && cur_out < to_end_va) {
      const u16 w0 = read_u16_safe(env, cur_in);
      if (w0 < 0x80u) {
        env->write_u8(env->user, cur_out, (u8)w0);
        cur_in += 2;
        cur_out += 1;
      } else if (w0 < 0x800u) {
        if (to_end_va - cur_out < 2) { res = kCodecvtPartial; break; }
        env->write_u8(env->user, cur_out, (u8)(0xC0u | (w0 >> 6)));
        env->write_u8(env->user, cur_out + 1, (u8)(0x80u | (w0 & 0x3Fu)));
        cur_in += 2;
        cur_out += 2;
      } else if (w0 >= 0xD800u && w0 <= 0xDBFFu) {
        if (from_end_va - cur_in < 4) { res = kCodecvtPartial; break; }
        const u16 w1 = read_u16_safe(env, cur_in + 2);
        if (w1 < 0xDC00u || w1 > 0xDFFFu) { res = kCodecvtError; break; }
        if (to_end_va - cur_out < 4) { res = kCodecvtPartial; break; }
        const u32 cp = 0x10000u + (((u32)(w0 - 0xD800u) << 10) | (u32)(w1 - 0xDC00u));
        env->write_u8(env->user, cur_out, (u8)(0xF0u | (cp >> 18)));
        env->write_u8(env->user, cur_out + 1, (u8)(0x80u | ((cp >> 12) & 0x3Fu)));
        env->write_u8(env->user, cur_out + 2, (u8)(0x80u | ((cp >> 6) & 0x3Fu)));
        env->write_u8(env->user, cur_out + 3, (u8)(0x80u | (cp & 0x3Fu)));
        cur_in += 4;
        cur_out += 4;
      } else if (w0 >= 0xDC00u && w0 <= 0xDFFFu) {
        res = kCodecvtError;
        break;
      } else {
        if (to_end_va - cur_out < 3) { res = kCodecvtPartial; break; }
        env->write_u8(env->user, cur_out, (u8)(0xE0u | (w0 >> 12)));
        env->write_u8(env->user, cur_out + 1, (u8)(0x80u | ((w0 >> 6) & 0x3Fu)));
        env->write_u8(env->user, cur_out + 2, (u8)(0x80u | (w0 & 0x3Fu)));
        cur_in += 2;
        cur_out += 3;
      }
    }
  } else {
    while (cur_in + 2 <= from_end_va && cur_out < to_end_va) {
      const u16 wc = read_u16_safe(env, cur_in);
      if (wc > 0xFFu) {
        res = kCodecvtError;
        break;
      }
      env->write_u8(env->user, cur_out, (u8)wc);
      cur_in += 2;
      cur_out += 1;
    }
  }
  if (state_va && res == kCodecvtOk) env->write_i32(env->user, state_va, 0);
  if (from_next_va) env->write_ptr(env->user, from_next_va, cur_in);
  if (to_next_va) env->write_ptr(env->user, to_next_va, cur_out);
  return res;
}

extern "C" i32 trt_msvcp120_codecvt_wchar_in(const trt_msvcp140_env* env, u64 self_va,
                                             u64 state_va, u64 from_va, u64 from_end_va,
                                             u64 from_next_va, u64 to_va, u64 to_end_va,
                                             u64 to_next_va) {
  if (!env) return kCodecvtError;
  if (env->vcall_codecvt_do_in) {
    return env->vcall_codecvt_do_in(env->user, self_va, state_va, from_va, from_end_va,
                                    from_next_va, to_va, to_end_va, to_next_va);
  }
  return trt_msvcp120_codecvt_wchar_do_in(env, self_va, state_va, from_va, from_end_va,
                                          from_next_va, to_va, to_end_va, to_next_va);
}

extern "C" i32 trt_msvcp120_codecvt_wchar_out(const trt_msvcp140_env* env, u64 self_va,
                                              u64 state_va, u64 from_va, u64 from_end_va,
                                              u64 from_next_va, u64 to_va, u64 to_end_va,
                                              u64 to_next_va) {
  if (!env) return kCodecvtError;
  if (env->vcall_codecvt_do_out) {
    return env->vcall_codecvt_do_out(env->user, self_va, state_va, from_va, from_end_va,
                                     from_next_va, to_va, to_end_va, to_next_va);
  }
  return trt_msvcp120_codecvt_wchar_do_out(env, self_va, state_va, from_va, from_end_va,
                                           from_next_va, to_va, to_end_va, to_next_va);
}

// ---- Wine-port module 5: msvcp140 condition variables & xtime helpers ----
// Wine source: dlls/msvcp90/misc.c:628-693, 832-906 and msvcp_main.c:151-203,
// compiled for _MSVCP_VER >= 140 @ pinned commit 42c95e676ec8 (Release 12.0-rc1).
//
// POSIX->Host/UWP adapter mapping (wine-port-design.md section 3):
// - Wine's _MSVCP_VER >= 140 condvar (msvcp_main.c:151-203) already delegates
//   directly to Windows CONDITION_VARIABLE + SRWLOCK. On the Tiramisu host side,
//   _Mtx_* uses host std::recursive_mutex keyed by guest _Mtx_t VA
//   (g_pe64_msvcp_mtx on PE64, x86_crt_state::guest_mtx on PE32), so _Cnd_*
//   maps CONDITION_VARIABLE -> std::condition_variable_any keyed by guest _Cnd_t
//   VA (trt_msvcp_cnd_table). Wait pairs via std::unique_lock<std::recursive_mutex>
//   (std::adopt_lock) -> wait / wait_for -> release(). No pthread_* in ported
//   code; no host pointer is ever written into guest memory.
// - Mutex lock-depth contract: Wine's _Mtx_t tracks thread_id + recursion count
//   and drops/re-acquires one level (_Mtx_clear_owner / _Mtx_reset_owner,
//   misc.c:716-725, 818-830). Tiramisu's _Mtx_* host map holds plain
//   std::recursive_mutex with no owner/count tracking, so single-level adopt+
//   release matches the count == 1 contract (std::condition_variable requires
//   the mutex held once by the calling thread); recursive count > 1 before wait
//   is out of contract.
// - Return-code resolution: MSVC STL __msvc_threads_core.hpp:28 defines
//   `enum class _Thrd_result : int { _Success, _Nomem, _Timedout, _Busy, _Error };`
//   (_Success = 0, _Timedout = 2, _Error = 4), matching Wine misc.c:832, 875,
//   887, 893, 899 (`#define CND_TIMEDOUT 2`). Note on conflict: Wine misc.c:715
//   uses MTX_LOCKED = 3 (_Busy) for _Mtx_trylock whereas pre-existing
//   x86_bridge.cpp:4830 returns 1 on busy; _Mtx_trylock is left unchanged, and
//   _Cnd_* uses the exact MSVC/Wine codes (0 = success, 2 = timeout, 4 = error).

namespace {

constexpr i32 kCndSuccess = 0;
constexpr i32 kCndTimedout = 2;  // MSVC _Thrd_result::_Timedout / Wine CND_TIMEDOUT
constexpr i32 kCndError = 4;     // MSVC _Thrd_result::_Error
constexpr i64 kCndNanosecPerSec = 1000000000LL;
constexpr i64 kCndNanosecPerMillisec = 1000000LL;
constexpr i64 kCndMillisecPerSec = 1000LL;

std::shared_ptr<std::condition_variable_any> cnd_lookup(trt_msvcp_cnd_table* tbl, u64 cnd_va) {
  if (!tbl || !cnd_va) return nullptr;
  std::lock_guard<std::mutex> lk(tbl->guard);
  auto it = tbl->map.find(cnd_va);
  return it == tbl->map.end() ? nullptr : it->second;
}

}  // namespace

// Wine dlls/msvcp90/misc.c:662-682 @ 42c95e676ec8 (_Xtime_diff_to_millis2)
extern "C" i32 trt_msvcp140_xtime_diff_to_millis2(i64 t1_sec, i32 t1_nsec,
                                                  i64 t2_sec, i32 t2_nsec) {
  i64 diff_nsec = static_cast<i64>(t1_nsec) - static_cast<i64>(t2_nsec);
  i64 nsec_carry = diff_nsec / kCndNanosecPerSec;
  diff_nsec %= kCndNanosecPerSec;
  if (diff_nsec < 0) {
    --nsec_carry;
    diff_nsec += kCndNanosecPerSec;
  }
  // nsec_carry is in [-5, +4], so wide second differences resolve without overflow.
  constexpr i64 kMaxWaitSec = static_cast<i64>(INT32_MAX) / kCndMillisecPerSec;
  if (t2_sec > INT64_MIN + 10 && t1_sec < t2_sec - 10) return 0;
  if (t2_sec < INT64_MAX - (kMaxWaitSec + 10) && t1_sec > t2_sec + kMaxWaitSec + 10) {
    return INT32_MAX;
  }
  const i64 diff_sec = (t1_sec - t2_sec) + nsec_carry;
  if (diff_sec < 0) return 0;
  if (diff_sec > kMaxWaitSec) return INT32_MAX;
  const i64 ms = diff_sec * kCndMillisecPerSec +
                 (diff_nsec + kCndNanosecPerMillisec - 1) / kCndNanosecPerMillisec;
  return ms > INT32_MAX ? INT32_MAX : static_cast<i32>(ms);
}

// Wine dlls/msvcp90/misc.c:628-659, 685-693 @ 42c95e676ec8 (_Xtime_diff_to_millis)
// xtime layout (misc.c:629-632): __time64_t sec (+0, 8B), MSVCRT_long nsec (+8, 4B),
// 1970-01-01 Unix epoch (matching _Xtime_get_ticks misc.c:642). Returns -1 on invalid xt_va.
extern "C" i32 trt_msvcp140_xtime_diff_to_millis(const trt_msvcp140_env* env, u64 xt_va) {
  if (!env || !xt_va || !env->host_ptr || !env->read_i64 || !env->read_i32) return -1;
  if (!env->host_ptr(env->user, xt_va, 12u)) return -1;
  const i64 t_sec = env->read_i64(env->user, xt_va);
  const i32 t_nsec = env->read_i32(env->user, xt_va + 8u);
  const i64 ns_now = static_cast<i64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  i64 now_sec = ns_now / kCndNanosecPerSec;
  i32 now_nsec = static_cast<i32>(ns_now % kCndNanosecPerSec);
  if (now_nsec < 0) {
    --now_sec;
    now_nsec += static_cast<i32>(kCndNanosecPerSec);
  }
  return trt_msvcp140_xtime_diff_to_millis2(t_sec, t_nsec, now_sec, now_nsec);
}

// run53 (Spider-Man): _Xtime_get_ticks (Wine dlls/msvcp90/misc.c:642 @
// 42c95e676ec8). Fills the _Timespec64 {i64 sec; i32 nsec;} with the current
// time and returns it as nanoseconds since the epoch.
extern "C" i64 trt_msvcp140_xtime_get_ticks(const trt_msvcp140_env* env, u64 xt_va) {
  if (!env || !xt_va || !env->host_ptr || !env->write_i64 || !env->write_i32) return -1;
  if (!env->host_ptr(env->user, xt_va, 12u)) return -1;
  const i64 ns_now = static_cast<i64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  const i64 now_sec = ns_now / kCndNanosecPerSec;
  const i32 now_nsec = static_cast<i32>(ns_now % kCndNanosecPerSec);
  env->write_i64(env->user, xt_va, now_sec);
  env->write_i32(env->user, xt_va + 8u, now_nsec);
  return ns_now;
}

// Wine dlls/msvcp90/misc.c:852-858, msvcp_main.c:175-178 @ 42c95e676ec8 (_Cnd_init_in_situ)
void trt_msvcp140_cnd_init_in_situ(const trt_msvcp140_env* env,
                                   trt_msvcp_cnd_table* tbl, u64 cnd_va) {
  if (!env || !tbl || !cnd_va) return;
  if (env->write_ptr) env->write_ptr(env->user, cnd_va, 0);
  auto cv = std::make_shared<std::condition_variable_any>();
  std::lock_guard<std::mutex> lk(tbl->guard);
  tbl->map[cnd_va] = std::move(cv);
}

// Wine dlls/msvcp90/misc.c:902-906, msvcp_main.c:180-182 @ 42c95e676ec8 (_Cnd_destroy_in_situ)
void trt_msvcp140_cnd_destroy_in_situ(trt_msvcp_cnd_table* tbl, u64 cnd_va) {
  if (!tbl || !cnd_va) return;
  std::shared_ptr<std::condition_variable_any> cv;
  {
    std::lock_guard<std::mutex> lk(tbl->guard);
    auto it = tbl->map.find(cnd_va);
    if (it != tbl->map.end()) {
      cv = std::move(it->second);
      tbl->map.erase(it);
    }
  }
  if (cv) cv->notify_all();
}

// Wine dlls/msvcp90/misc.c:867-876, msvcp_main.c:184-187 @ 42c95e676ec8 (_Cnd_wait)
i32 trt_msvcp140_cnd_wait(const trt_msvcp140_env* env,
                          trt_msvcp_cnd_table* tbl,
                          trt_msvcp_mtx_finder find_mtx,
                          u64 cnd_va, u64 mtx_va) {
  if (!env || !tbl || !find_mtx || !cnd_va || !mtx_va) return kCndError;
  auto cv = cnd_lookup(tbl, cnd_va);
  if (!cv) return kCndError;
  auto mtx = find_mtx(env->user, mtx_va);
  if (!mtx) return kCndError;
  std::unique_lock<std::recursive_mutex> lk(*mtx, std::adopt_lock);
  cv->wait(lk);
  lk.release();
  return kCndSuccess;
}

// Wine dlls/msvcp90/misc.c:878-888, msvcp_main.c:189-192 @ 42c95e676ec8 (_Cnd_timedwait)
i32 trt_msvcp140_cnd_timedwait(const trt_msvcp140_env* env,
                               trt_msvcp_cnd_table* tbl,
                               trt_msvcp_mtx_finder find_mtx,
                               u64 cnd_va, u64 mtx_va, u64 xt_va) {
  if (!env || !tbl || !find_mtx || !cnd_va || !mtx_va || !xt_va) return kCndError;
  const i32 ms = trt_msvcp140_xtime_diff_to_millis(env, xt_va);
  if (ms < 0) return kCndError;
  auto cv = cnd_lookup(tbl, cnd_va);
  if (!cv) return kCndError;
  auto mtx = find_mtx(env->user, mtx_va);
  if (!mtx) return kCndError;
  std::unique_lock<std::recursive_mutex> lk(*mtx, std::adopt_lock);
  const std::cv_status st = cv->wait_for(lk, std::chrono::milliseconds(ms));
  lk.release();
  return (st == std::cv_status::timeout) ? kCndTimedout : kCndSuccess;
}

// Wine dlls/msvcp90/misc.c:896-900, msvcp_main.c:194-197 @ 42c95e676ec8 (_Cnd_signal)
i32 trt_msvcp140_cnd_signal(trt_msvcp_cnd_table* tbl, u64 cnd_va) {
  auto cv = cnd_lookup(tbl, cnd_va);
  if (!cv) return kCndError;
  cv->notify_one();
  return kCndSuccess;
}

// Wine dlls/msvcp90/misc.c:890-894, msvcp_main.c:199-202 @ 42c95e676ec8 (_Cnd_broadcast)
i32 trt_msvcp140_cnd_broadcast(trt_msvcp_cnd_table* tbl, u64 cnd_va) {
  auto cv = cnd_lookup(tbl, cnd_va);
  if (!cv) return kCndError;
  cv->notify_all();
  return kCndSuccess;
}

// Wine dlls/msvcp90/misc.c:915-1013 @ 42c95e676ec8 (_Cnd_register_at_thread_exit /
// _Cnd_unregister_at_thread_exit / _Cnd_do_broadcast_at_thread_exit).
// Wine keys the queue by GetCurrentThreadId(); the host equivalent here is the
// std::thread::id of the host thread running the guest thread (Tiramisu guest
// threads are host pthreads, see bridge_thread.cpp). The queue itself holds only
// guest VAs, never host pointers, and is drained from the DLL_THREAD_DETACH
// notification (trt_msvcp140_cnd_thread_exit).
namespace {

struct cnd_exit_entry {
  u64 tid;
  u64 cnd_va;
  u64 mtx_va;
  u64 owned_va;
};

std::mutex g_cnd_exit_guard;
std::vector<cnd_exit_entry> g_cnd_exit_list;

u64 cnd_exit_thread_key() {
  return (u64)std::hash<std::thread::id>{}(std::this_thread::get_id());
}

}  // namespace

void trt_msvcp140_cnd_register_at_thread_exit(u64 cnd_va, u64 mtx_va, u64 owned_va) {
  if (!cnd_va) return;
  std::lock_guard<std::mutex> lk(g_cnd_exit_guard);
  g_cnd_exit_list.push_back(cnd_exit_entry{cnd_exit_thread_key(), cnd_va, mtx_va, owned_va});
}

void trt_msvcp140_cnd_unregister_at_thread_exit(u64 mtx_va) {
  std::lock_guard<std::mutex> lk(g_cnd_exit_guard);
  for (size_t i = 0; i < g_cnd_exit_list.size();) {
    if (g_cnd_exit_list[i].mtx_va != mtx_va) {
      ++i;
      continue;
    }
    g_cnd_exit_list.erase(g_cnd_exit_list.begin() + (std::ptrdiff_t)i);
  }
}

void trt_msvcp140_cnd_do_broadcast_at_thread_exit(const trt_msvcp140_env* env,
                                                  trt_msvcp_cnd_table* tbl) {
  if (!env || !tbl) return;
  const u64 self = cnd_exit_thread_key();
  std::vector<cnd_exit_entry> mine;
  {
    std::lock_guard<std::mutex> lk(g_cnd_exit_guard);
    for (size_t i = 0; i < g_cnd_exit_list.size();) {
      if (g_cnd_exit_list[i].tid != self) {
        ++i;
        continue;
      }
      mine.push_back(g_cnd_exit_list[i]);
      g_cnd_exit_list.erase(g_cnd_exit_list.begin() + (std::ptrdiff_t)i);
    }
  }
  for (const cnd_exit_entry& e : mine) {
    if (e.mtx_va && env->mtx_unlock) env->mtx_unlock(env->user, e.mtx_va);
    trt_msvcp140_cnd_broadcast(tbl, e.cnd_va);
    if (e.owned_va) env->write_i32(env->user, e.owned_va, 1);
  }
}
