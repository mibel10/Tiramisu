// tiramisu/tests/test_mfc.cpp
// MFC/ATL legacy honesty bundle slice 1 (R15): real CStringA/CStringW
// core over the documented CStringData layout (guest inline reads see
// true length/chars), named-fail CWnd/CDialog creation and ATL COM
// registration, real ATL COM-pointer/HIMETRIC/version helpers, and ABI
// arity answers for every registered mfc140/mfc140u/atl140 symbol.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_mfc.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond, msg)                                        \
  do {                                                          \
    ++g_checks;                                                 \
    if (!(cond)) {                                              \
      ++g_failures;                                             \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);            \
    }                                                           \
  } while (0)

struct StrObj {
  void* psz;
};
// Documented CStringData header (x64): mgr, nDataLength, nAllocLength,
// nRefs, padding; characters follow.
struct StrData {
  void* mgr;
  int data_len;
  int alloc_len;
  int refs;
  int pad;
};
static StrData* data_of(StrObj* s) {
  return (StrData*)((char*)s->psz - sizeof(StrData));
}

template <typename F>
static F resolve(const char* mod, const char* sym) {
  void* p = trt_resolve_module(nullptr, mod, sym, 0);
  if (!p) printf("UNRESOLVED %s!%s\n", mod, sym);
  return (F)p;
}

typedef void*(TRT_GUEST_ABI* FnCtorCstrA)(StrObj*, const char*);
typedef void*(TRT_GUEST_ABI* FnCtorEmpty)(StrObj*);
typedef void*(TRT_GUEST_ABI* FnCtorCopy)(StrObj*, const StrObj*);
typedef void(TRT_GUEST_ABI* FnDtor)(StrObj*);
typedef StrObj*(TRT_GUEST_ABI* FnAssignCstrA)(StrObj*, const char*);
typedef StrObj*(TRT_GUEST_ABI* FnAppendAssignCstrA)(StrObj*, const char*);
typedef int(TRT_GUEST_ABI* FnGetLength)(const StrObj*);
typedef const char*(TRT_GUEST_ABI* FnGetStringA)(const StrObj*);
typedef void(TRT_GUEST_ABI* FnFormatA)(StrObj*, const char*, ...);
typedef StrObj(TRT_GUEST_ABI* FnLeft)(const StrObj*, int);
typedef int(TRT_GUEST_ABI* FnFindA)(const StrObj*, const char*, int);
typedef int(TRT_GUEST_ABI* FnCompareA)(const StrObj*, const char*);
typedef char*(TRT_GUEST_ABI* FnGetBuffer)(StrObj*, int);
typedef void(TRT_GUEST_ABI* FnReleaseBuffer)(StrObj*, int);
typedef void(TRT_GUEST_ABI* FnEmpty)(StrObj*);
typedef int(TRT_GUEST_ABI* FnLoadString)(StrObj*, unsigned int);
typedef u16*(TRT_GUEST_ABI* FnAllocSysString)(const StrObj*);

static const char* kCtorA =
    "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@"
    "QEAA@PEBD@Z";
static const char* kCtorW =
    "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@"
    "ATL@@QEAA@PEB_W@Z";
static const char* kCtorEmptyA =
    "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@"
    "QEAA@XZ";
static const char* kCtorCopyA =
    "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@"
    "QEAA@AEBV01@@Z";
static const char* kDtorA = "??1?$CSimpleStringT@D@ATL@@QEAA@XZ";
static const char* kAssignA =
    "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@"
    "QEAAAEAV01@PEBD@Z";
static const char* kAppendAssignA =
    "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@"
    "QEAAAEAV01@PEBD@Z";
static const char* kGetLengthA = "?GetLength@?$CSimpleStringT@D@ATL@@QEBAHXZ";
static const char* kGetStringA =
    "?GetString@?$CSimpleStringT@D@ATL@@QEBAPEBDXZ";
static const char* kFormatA =
    "?Format@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@"
    "ATL@@QEAAXPEBDZZ";
static const char* kLeftA =
    "?Left@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@"
    "ATL@@QEBA?AV12@H@Z";
static const char* kFindA =
    "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@"
    "ATL@@QEBAHPEBDH@Z";
static const char* kCompareA =
    "?Compare@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@"
    "ATL@@QEBAHPEBD@Z";
static const char* kGetBufferA =
    "?GetBuffer@?$CSimpleStringT@D@ATL@@QEAAPEADH@Z";
static const char* kReleaseBufferA =
    "?ReleaseBuffer@?$CSimpleStringT@D@ATL@@QEAAXH@Z";
static const char* kEmptyA = "?Empty@?$CSimpleStringT@D@ATL@@QEAAXXZ";
static const char* kLoadStringA =
    "?LoadString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@"
    "ATL@@@ATL@@QEAAHI@Z";
static const char* kAllocSysStringA =
    "?AllocSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@"
    "@ATL@@@ATL@@QEBAPEA_WXZ";

int main() {
  trt_bridge_register_mfc();
  trt_bridge_register_mfc();  // idempotent

  CHECK(trt_module_route("mfc140.dll") == TRT_ROUTE_BUILTIN, "mfc140 route");
  CHECK(trt_module_route("mfc140u.dll") == TRT_ROUTE_BUILTIN, "mfc140u route");
  CHECK(trt_module_route("atl140.dll") == TRT_ROUTE_BUILTIN, "atl140 route");

  // ---- CStringA real core ----
  auto ctor_a = resolve<FnCtorCstrA>("mfc140.dll", kCtorA);
  auto ctor_empty = resolve<FnCtorEmpty>("mfc140.dll", kCtorEmptyA);
  auto ctor_copy = resolve<FnCtorCopy>("mfc140.dll", kCtorCopyA);
  auto dtor = resolve<FnDtor>("mfc140.dll", kDtorA);
  auto assign = resolve<FnAssignCstrA>("mfc140.dll", kAssignA);
  auto append_assign =
      resolve<FnAppendAssignCstrA>("mfc140.dll", kAppendAssignA);
  auto get_length = resolve<FnGetLength>("mfc140.dll", kGetLengthA);
  auto get_string = resolve<FnGetStringA>("mfc140.dll", kGetStringA);
  CHECK(ctor_a && ctor_empty && ctor_copy && dtor && assign &&
            append_assign && get_length && get_string,
        "CStringA symbols resolve");

  StrObj s{nullptr};
  ctor_a(&s, "hello");
  CHECK(get_length(&s) == 5, "CStringA length");
  CHECK(strcmp(get_string(&s), "hello") == 0, "CStringA chars");
  // Guest inline view: header directly before the character buffer.
  CHECK(data_of(&s)->data_len == 5, "CStringData nDataLength");
  CHECK(data_of(&s)->alloc_len >= 5, "CStringData nAllocLength");
  CHECK(data_of(&s)->refs == 1, "CStringData nRefs");
  CHECK(data_of(&s)->mgr != nullptr, "CStringData pStringMgr");

  StrObj copy{nullptr};
  ctor_copy(&copy, &s);
  CHECK(data_of(&s)->refs == 2, "copy shares data (refs=2)");
  assign(&copy, "changed!");
  CHECK(strcmp(get_string(&s), "hello") == 0,
        "copy-on-write: original unchanged");
  CHECK(strcmp(get_string(&copy), "changed!") == 0, "copy assigned");
  dtor(&copy);

  append_assign(&s, " world");
  CHECK(strcmp(get_string(&s), "hello world") == 0, "operator+= appends");

  auto format_a = resolve<FnFormatA>("mfc140.dll", kFormatA);
  CHECK(format_a != nullptr, "Format resolves");
  format_a(&s, "%s=%d", "answer", 42);
  CHECK(strcmp(get_string(&s), "answer=42") == 0, "Format %s/%d");

  auto left = resolve<FnLeft>("mfc140.dll", kLeftA);
  StrObj l = left(&s, 6);
  CHECK(strcmp(get_string(&l), "answer") == 0, "Left returns by value");
  dtor(&l);

  auto find_a = resolve<FnFindA>("mfc140.dll", kFindA);
  CHECK(find_a(&s, "=4", 0) == 6, "Find substring");
  CHECK(find_a(&s, "nope", 0) == -1, "Find missing = -1");
  auto compare_a = resolve<FnCompareA>("mfc140.dll", kCompareA);
  CHECK(compare_a(&s, "answer=42") == 0, "Compare equal");
  CHECK(compare_a(&s, "answer=43") < 0, "Compare less");

  auto get_buffer = resolve<FnGetBuffer>("mfc140.dll", kGetBufferA);
  auto release_buffer =
      resolve<FnReleaseBuffer>("mfc140.dll", kReleaseBufferA);
  char* buf = get_buffer(&s, 32);
  CHECK(buf != nullptr, "GetBuffer");
  strcpy(buf, "via buffer");
  release_buffer(&s, -1);
  CHECK(get_length(&s) == 10 && strcmp(get_string(&s), "via buffer") == 0,
        "GetBuffer/ReleaseBuffer round-trip");

  auto alloc_sys = resolve<FnAllocSysString>("mfc140.dll", kAllocSysStringA);
  u16* bstr = alloc_sys(&s);
  CHECK(bstr != nullptr, "AllocSysString");
  if (bstr) {
    CHECK(((u32*)bstr)[-1] == 20, "BSTR byte-length prefix");
    CHECK(bstr[0] == 'v' && bstr[9] == 'r' && bstr[10] == 0, "BSTR chars");
  }

  auto load_string = resolve<FnLoadString>("mfc140.dll", kLoadStringA);
  CHECK(load_string(&s, 1234) == 0, "LoadString FALSE (named, not fake)");
  CHECK(get_length(&s) == 0, "LoadString empties");
  int cls = -1;
  CHECK(trt_symbol_class("mfc140.dll", kLoadStringA, &cls) &&
            cls == TRT_IMPL_NAMED_SILENT,
        "LoadString class NAMED_SILENT");
  CHECK(trt_symbol_class("mfc140.dll", kCtorA, &cls) &&
            cls == TRT_IMPL_REAL,
        "CString ctor class REAL");

  auto empty = resolve<FnEmpty>("mfc140.dll", kEmptyA);
  assign(&s, "x");
  empty(&s);
  CHECK(get_length(&s) == 0 && get_string(&s)[0] == 0, "Empty");
  dtor(&s);

  StrObj e{nullptr};
  ctor_empty(&e);
  CHECK(get_length(&e) == 0 && get_string(&e)[0] == 0, "empty ctor");
  dtor(&e);

  // ---- CStringW in mfc140u ----
  typedef void*(TRT_GUEST_ABI* FnCtorCstrW)(StrObj*, const u16*);
  auto ctor_w = resolve<FnCtorCstrW>("mfc140u.dll", kCtorW);
  CHECK(ctor_w != nullptr, "CStringW ctor resolves in mfc140u");
  static const u16 kWide[] = {'w', 'i', 'd', 'e', 0};
  StrObj w{nullptr};
  ctor_w(&w, kWide);
  CHECK(data_of(&w)->data_len == 4, "CStringW length in header");
  CHECK(((const u16*)w.psz)[0] == 'w' && ((const u16*)w.psz)[3] == 'e',
        "CStringW chars");
  auto dtor_w = resolve<FnDtor>("mfc140u.dll",
                                "??1?$CSimpleStringT@_W@ATL@@QEAA@XZ");
  dtor_w(&w);

  // ---- CWnd/CDialog named failure, never fake success ----
  typedef void*(TRT_GUEST_ABI* FnUiCtor)(void*);
  typedef int(TRT_GUEST_ABI* FnCreateW)(void*, const u16*, const u16*,
                                        unsigned int, const void*, void*,
                                        unsigned int, void*);
  typedef long long(TRT_GUEST_ABI* FnDoModal)(void*);
  char obj[256] = {};
  auto wnd_ctor = resolve<FnUiCtor>("mfc140u.dll", "??0CWnd@@QEAA@XZ");
  CHECK(wnd_ctor != nullptr && wnd_ctor(obj) == obj, "CWnd ctor returns this");
  auto create_w = resolve<FnCreateW>(
      "mfc140u.dll",
      "?Create@CWnd@@UEAAHPEB_W0KAEBURECT@@PEAV1@IPEAVCCreateContext@@@Z");
  CHECK(create_w != nullptr, "CWnd::Create (W) resolves in mfc140u");
  static const u16 kCls[] = {'C', 'l', 's', 0};
  long rect[4] = {0, 0, 100, 100};
  CHECK(create_w(obj, kCls, kCls, 0, rect, nullptr, 0, nullptr) == 0,
        "CWnd::Create FALSE (no fabricated window)");
  CHECK(trt_symbol_class(
            "mfc140u.dll",
            "?Create@CWnd@@UEAAHPEB_W0KAEBURECT@@PEAV1@IPEAVCCreateContext@@"
            "@Z",
            &cls) &&
            cls == TRT_IMPL_NAMED_SILENT,
        "CWnd::Create class NAMED_SILENT");
  // The ANSI spelling belongs to mfc140, not mfc140u.
  CHECK(trt_resolve_module(
            nullptr, "mfc140u.dll",
            "?Create@CWnd@@UEAAHPEBD0KAEBURECT@@PEAV1@IPEAVCCreateContext@@@Z",
            0) == nullptr,
        "ANSI CWnd::Create not in mfc140u");
  auto do_modal =
      resolve<FnDoModal>("mfc140u.dll", "?DoModal@CDialog@@UEAA_JXZ");
  CHECK(do_modal != nullptr && do_modal(obj) == -1,
        "CDialog::DoModal -1 (no fabricated dialog)");

  typedef int(TRT_GUEST_ABI* FnAfxMsg)(const char*, unsigned int,
                                        unsigned int);
  auto afx_msg = resolve<FnAfxMsg>("mfc140.dll", "?AfxMessageBox@@YAHPEBDII@Z");
  CHECK(afx_msg != nullptr && afx_msg("hi", 0, 0) == 0,
        "AfxMessageBox failure return");

  // ---- ATL: real helpers + named registration failure ----
  typedef unsigned int(TRT_GUEST_ABI* FnAtlVersion)(void*);
  auto atl_version = resolve<FnAtlVersion>("atl140.dll", "AtlGetVersion");
  CHECK(atl_version != nullptr && atl_version(nullptr) == 0x0E00,
        "AtlGetVersion 14.0");
  typedef void(TRT_GUEST_ABI* FnHiMetric)(const long*, long*);
  auto hi2px = resolve<FnHiMetric>("atl140.dll", "AtlHiMetricToPixel");
  long hi[2] = {2540, 1270}, px[2] = {0, 0};
  hi2px(hi, px);
  CHECK(px[0] == 96 && px[1] == 48, "AtlHiMetricToPixel 2540->96dpi");
  auto px2hi = resolve<FnHiMetric>("atl140.dll", "AtlPixelToHiMetric");
  long back[2] = {0, 0};
  px2hi(px, back);
  CHECK(back[0] == 2540 && back[1] == 1270, "AtlPixelToHiMetric round-trip");

  // AtlComPtrAssign with a fake COM object (real AddRef/Release calls).
  struct FakeCom {
    void** vtbl;
    int refs;
  };
  static void* fake_vtbl[3];
  struct FakeOps {
    static int TRT_GUEST_ABI qi(void*, const void*, void** out) {
      if (out) *out = nullptr;
      return (int)0x80004002;
    }
    static unsigned int TRT_GUEST_ABI addref(void* o) {
      return (unsigned int)++((FakeCom*)o)->refs;
    }
    static unsigned int TRT_GUEST_ABI release(void* o) {
      return (unsigned int)--((FakeCom*)o)->refs;
    }
  };
  fake_vtbl[0] = (void*)&FakeOps::qi;
  fake_vtbl[1] = (void*)&FakeOps::addref;
  fake_vtbl[2] = (void*)&FakeOps::release;
  FakeCom fake{fake_vtbl, 1};
  typedef void*(TRT_GUEST_ABI* FnComPtrAssign)(void**, void*);
  auto com_assign =
      resolve<FnComPtrAssign>("atl140.dll", "AtlComPtrAssign");
  void* slot = nullptr;
  CHECK(com_assign(&slot, &fake) == &fake && slot == &fake &&
            fake.refs == 2,
        "AtlComPtrAssign AddRefs");
  com_assign(&slot, nullptr);
  CHECK(slot == nullptr && fake.refs == 1, "AtlComPtrAssign Releases old");

  typedef int(TRT_GUEST_ABI* FnRegServer)(void*, int, void*);
  auto reg_server =
      resolve<FnRegServer>("atl140.dll", "AtlComModuleRegisterServer");
  CHECK(reg_server != nullptr &&
            reg_server(nullptr, 0, nullptr) == (int)0x80004001,
        "AtlComModuleRegisterServer E_NOTIMPL (never fake S_OK)");
  typedef int(TRT_GUEST_ABI* FnGetClassObject)(void*, void*, void*, void**);
  auto get_class =
      resolve<FnGetClassObject>("atl140.dll", "AtlComModuleGetClassObject");
  void* ppv = (void*)0x1;
  CHECK(get_class(nullptr, nullptr, nullptr, &ppv) == (int)0x80040154 &&
            ppv == nullptr,
        "AtlComModuleGetClassObject REGDB_E_CLASSNOTREG, ppv nulled");
  typedef int(TRT_GUEST_ABI* FnDllCanUnload)();
  auto can_unload = resolve<FnDllCanUnload>("atl140.dll", "DllCanUnloadNow");
  CHECK(can_unload != nullptr && can_unload() == 0, "DllCanUnloadNow S_OK");
  typedef int(TRT_GUEST_ABI* FnDllReg)();
  auto dll_reg = resolve<FnDllReg>("mfc140.dll", "DllRegisterServer");
  CHECK(dll_reg != nullptr && dll_reg() == (int)0x80004001,
        "mfc140 DllRegisterServer E_NOTIMPL");


  // ---- MFC remainder slice: CString remainder ----
  {
    typedef StrObj(TRT_GUEST_ABI* FnTokenize)(const StrObj*, const char*,
                                              int*);
    typedef StrObj(TRT_GUEST_ABI* FnSpan)(const StrObj*, const char*);
    typedef int(TRT_GUEST_ABI* FnCollate)(const StrObj*, const char*);
    typedef int(TRT_GUEST_ABI* FnReverseFind)(const StrObj*, int);
    typedef void(TRT_GUEST_ABI* FnTrimChar)(StrObj*, int);
    typedef void(TRT_GUEST_ABI* FnTrimSet)(StrObj*, const char*);
    const char* kCStrA =
        "@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@"
        "ATL@@";
    char sym[512];
    snprintf(sym, sizeof(sym), "?Tokenize%sQEBA?AV12@PEBDAEAH@Z", kCStrA);
    auto tokenize = resolve<FnTokenize>("mfc140.dll", sym);
    snprintf(sym, sizeof(sym), "?SpanIncluding%sQEBA?AV12@PEBD@Z", kCStrA);
    auto span_inc = resolve<FnSpan>("mfc140.dll", sym);
    snprintf(sym, sizeof(sym), "?Collate%sQEBAHPEBD@Z", kCStrA);
    auto collate = resolve<FnCollate>("mfc140.dll", sym);
    snprintf(sym, sizeof(sym), "?ReverseFind%sQEBAHD@Z", kCStrA);
    auto reverse_find = resolve<FnReverseFind>("mfc140.dll", sym);
    snprintf(sym, sizeof(sym), "?Trim%sQEAAXD@Z", kCStrA);
    auto trim_char = resolve<FnTrimChar>("mfc140.dll", sym);
    snprintf(sym, sizeof(sym), "?Trim%sQEAAXPEBD@Z", kCStrA);
    auto trim_set = resolve<FnTrimSet>("mfc140.dll", sym);
    CHECK(tokenize && span_inc && collate && reverse_find && trim_char &&
              trim_set,
          "CString remainder symbols resolve");
    StrObj csv{nullptr};
    ctor_a(&csv, "alpha,beta,,gamma");
    int start = 0;
    StrObj tok = tokenize(&csv, ",", &start);
    CHECK(strcmp(get_string(&tok), "alpha") == 0 && start == 6,
          "Tokenize first");
    dtor(&tok);
    tok = tokenize(&csv, ",", &start);
    CHECK(strcmp(get_string(&tok), "beta") == 0, "Tokenize second");
    dtor(&tok);
    tok = tokenize(&csv, ",", &start);
    CHECK(strcmp(get_string(&tok), "gamma") == 0 && start == -1,
          "Tokenize skips empty, ends -1");
    dtor(&tok);
    dtor(&csv);
    StrObj digits{nullptr};
    ctor_a(&digits, "123abc");
    StrObj span = span_inc(&digits, "0123456789");
    CHECK(strcmp(get_string(&span), "123") == 0, "SpanIncluding digits");
    dtor(&span);
    CHECK(collate(&digits, "123abc") == 0, "Collate equal");
    CHECK(reverse_find(&digits, 'b') == 4, "ReverseFind");
    CHECK(reverse_find(&digits, 'z') == -1, "ReverseFind missing");
    dtor(&digits);
    StrObj padded{nullptr};
    ctor_a(&padded, "xxhixx");
    trim_char(&padded, 'x');
    CHECK(strcmp(get_string(&padded), "hi") == 0, "Trim(char)");
    assign(&padded, "ababa");
    trim_set(&padded, "ab");
    CHECK(get_length(&padded) == 0, "Trim(set) all");
    dtor(&padded);
  }

  // ---- geometry ----
  {
    struct Pt {
      int x, y;
    };
    struct Rc {
      int left, top, right, bottom;
    };
    typedef int(TRT_GUEST_ABI* FnPtInRect)(const Rc*, Pt);
    typedef int(TRT_GUEST_ABI* FnIntersect)(Rc*, const Rc*, const Rc*);
    typedef void(TRT_GUEST_ABI* FnNormalize)(Rc*);
    auto pt_in = resolve<FnPtInRect>("mfc140.dll",
                                     "?PtInRect@CRect@@QEBAHUtagPOINT@@@Z");
    auto intersect = resolve<FnIntersect>(
        "mfc140.dll", "?IntersectRect@CRect@@QEAAHPEBUtagRECT@@0@Z");
    auto normalize =
        resolve<FnNormalize>("mfc140.dll", "?NormalizeRect@CRect@@QEAAXXZ");
    CHECK(pt_in && intersect && normalize, "CRect symbols resolve");
    Rc r{0, 0, 10, 10};
    CHECK(pt_in(&r, Pt{5, 5}) == 1, "PtInRect inside");
    CHECK(pt_in(&r, Pt{10, 5}) == 0, "PtInRect right edge excluded");
    Rc a{0, 0, 10, 10}, b{5, 5, 20, 20}, out{0, 0, 0, 0};
    CHECK(intersect(&out, &a, &b) == 1 && out.left == 5 && out.top == 5 &&
              out.right == 10 && out.bottom == 10,
          "IntersectRect");
    Rc flipped{10, 10, 0, 0};
    normalize(&flipped);
    CHECK(flipped.left == 0 && flipped.right == 10, "NormalizeRect");
  }

  // ---- CTime / CTimeSpan ----
  {
    setenv("TZ", "UTC0", 1);
    tzset();
    typedef void*(TRT_GUEST_ABI* FnTimeCtor)(void*, int, int, int, int, int,
                                             int, int);
    typedef int(TRT_GUEST_ABI* FnTimeField)(const void*);
    typedef StrObj(TRT_GUEST_ABI* FnTimeFormat)(const void*, const char*);
    typedef void*(TRT_GUEST_ABI* FnSpanCtor)(void*, int, int, int, int);
    typedef long long(TRT_GUEST_ABI* FnSpanDays)(const void*);
    auto time_ctor = resolve<FnTimeCtor>(
        "mfc140.dll", "??0CTime@@QEAA@HHHHHHH@Z");
    auto get_year =
        resolve<FnTimeField>("mfc140.dll", "?GetYear@CTime@@QEBAHXZ");
    auto get_month =
        resolve<FnTimeField>("mfc140.dll", "?GetMonth@CTime@@QEBAHXZ");
    auto get_day =
        resolve<FnTimeField>("mfc140.dll", "?GetDay@CTime@@QEBAHXZ");
    char sym[512];
    snprintf(sym, sizeof(sym),
             "?Format@CTime@@QEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?"
             "$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEBD@Z");
    auto time_format = resolve<FnTimeFormat>("mfc140.dll", sym);
    auto span_ctor = resolve<FnSpanCtor>(
        "mfc140.dll", "??0CTimeSpan@@QEAA@JHHH@Z");
    auto span_days =
        resolve<FnSpanDays>("mfc140.dll", "?GetDays@CTimeSpan@@QEBA_JXZ");
    CHECK(time_ctor && get_year && get_month && get_day && time_format &&
              span_ctor && span_days,
          "CTime symbols resolve");
    long long t = 0;
    time_ctor(&t, 2026, 12, 22, 11, 46, 55, -1);
    CHECK(get_year(&t) == 2026 && get_month(&t) == 12 && get_day(&t) == 22,
          "CTime fields round-trip (UTC)");
    StrObj fmt = time_format(&t, "%Y-%m-%d %H:%M");
    CHECK(strcmp(get_string(&fmt), "2026-12-22 11:46") == 0,
          "CTime::Format");
    dtor(&fmt);
    long long span = 0;
    span_ctor(&span, 2, 3, 4, 5);
    CHECK(span_days(&span) == 2, "CTimeSpan GetDays");
  }

  // ---- containers ----
  {
    typedef void*(TRT_GUEST_ABI* FnCtorObj)(void*);
    typedef void*(TRT_GUEST_ABI* FnCtorBlock)(void*, long long);
    typedef void(TRT_GUEST_ABI* FnDtorObj)(void*);
    typedef long long(TRT_GUEST_ABI* FnAddByte)(void*, int);
    typedef int(TRT_GUEST_ABI* FnGetAtByte)(const void*, long long);
    typedef long long(TRT_GUEST_ABI* FnAddStr)(void*, const StrObj*);
    typedef const StrObj*(TRT_GUEST_ABI* FnGetAtStr)(const void*,
                                                     long long);
    typedef void*(TRT_GUEST_ABI* FnAddTail)(void*, const StrObj*);
    typedef const StrObj*(TRT_GUEST_ABI* FnGetNext)(const void*, void**);
    typedef void(TRT_GUEST_ABI* FnMapSetAt)(void*, const StrObj*,
                                            const StrObj*);
    typedef int(TRT_GUEST_ABI* FnMapLookup)(const void*, const StrObj*,
                                            StrObj*);
    auto byte_ctor =
        resolve<FnCtorObj>("mfc140.dll", "??0CByteArray@@QEAA@XZ");
    auto byte_dtor =
        resolve<FnDtorObj>("mfc140.dll", "??1CByteArray@@UEAA@XZ");
    auto byte_add =
        resolve<FnAddByte>("mfc140.dll", "?Add@CByteArray@@QEAA_JE@Z");
    auto byte_getat =
        resolve<FnGetAtByte>("mfc140.dll", "?GetAt@CByteArray@@QEBAE_J@Z");
    CHECK(byte_ctor && byte_dtor && byte_add && byte_getat,
          "CByteArray symbols resolve");
    unsigned char byte_arr[64] = {};
    byte_ctor(byte_arr);
    CHECK(byte_add(byte_arr, 7) == 0 && byte_add(byte_arr, 9) == 1,
          "CByteArray::Add indices");
    CHECK(byte_getat(byte_arr, 0) == 7 && byte_getat(byte_arr, 1) == 9,
          "CByteArray::GetAt");
    // Guest inline view: m_nSize at offset 16.
    CHECK(*(long long*)(byte_arr + 16) == 2, "CByteArray m_nSize layout");
    byte_dtor(byte_arr);

    char sym[512];
    auto strarr_ctor =
        resolve<FnCtorObj>("mfc140.dll", "??0CStringArray@@QEAA@XZ");
    auto strarr_dtor =
        resolve<FnDtorObj>("mfc140.dll", "??1CStringArray@@UEAA@XZ");
    snprintf(sym, sizeof(sym), "?Add@CStringArray@@QEAA_JAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z");
    auto strarr_add = resolve<FnAddStr>("mfc140.dll", sym);
    snprintf(sym, sizeof(sym),
             "?GetAt@CStringArray@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z");
    auto strarr_getat = resolve<FnGetAtStr>("mfc140.dll", sym);
    CHECK(strarr_ctor && strarr_dtor && strarr_add && strarr_getat,
          "CStringArray symbols resolve");
    unsigned char str_arr[64] = {};
    strarr_ctor(str_arr);
    StrObj one{nullptr}, two{nullptr};
    ctor_a(&one, "one");
    ctor_a(&two, "two");
    strarr_add(str_arr, &one);
    strarr_add(str_arr, &two);
    CHECK(strcmp(get_string(strarr_getat(str_arr, 1)), "two") == 0,
          "CStringArray::GetAt");
    dtor(&one);
    dtor(&two);
    CHECK(strcmp(get_string(strarr_getat(str_arr, 0)), "one") == 0,
          "CStringArray owns copies");
    strarr_dtor(str_arr);

    auto list_ctor =
        resolve<FnCtorBlock>("mfc140.dll", "??0CStringList@@QEAA@_J@Z");
    auto list_dtor =
        resolve<FnDtorObj>("mfc140.dll", "??1CStringList@@UEAA@XZ");
    snprintf(sym, sizeof(sym),
             "?AddTail@CStringList@@QEAAPEAU__POSITION@@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z");
    auto list_add_tail = resolve<FnAddTail>("mfc140.dll", sym);
    snprintf(sym, sizeof(sym),
             "?GetNext@CStringList@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AEAPEAU__POSITION@@@Z");
    auto list_get_next = resolve<FnGetNext>("mfc140.dll", sym);
    CHECK(list_ctor && list_dtor && list_add_tail && list_get_next,
          "CStringList symbols resolve");
    unsigned char list_obj[96] = {};
    list_ctor(list_obj, 10);
    StrObj first{nullptr}, second{nullptr};
    ctor_a(&first, "first");
    ctor_a(&second, "second");
    void* pos = list_add_tail(list_obj, &first);
    list_add_tail(list_obj, &second);
    CHECK(pos != nullptr, "CStringList::AddTail POSITION");
    CHECK(*(long long*)(list_obj + 24) == 2, "CStringList m_nCount layout");
    const StrObj* v = list_get_next(list_obj, &pos);
    CHECK(v && strcmp(get_string(v), "first") == 0 && pos != nullptr,
          "CStringList::GetNext first");
    v = list_get_next(list_obj, &pos);
    CHECK(v && strcmp(get_string(v), "second") == 0 && pos == nullptr,
          "CStringList::GetNext second, ends NULL");
    dtor(&first);
    dtor(&second);
    list_dtor(list_obj);

    auto map_ctor = resolve<FnCtorBlock>(
        "mfc140.dll", "??0CMapStringToString@@QEAA@_J@Z");
    auto map_dtor =
        resolve<FnDtorObj>("mfc140.dll", "??1CMapStringToString@@UEAA@XZ");
    snprintf(sym, sizeof(sym),
             "?SetAt@CMapStringToString@@QEAAXAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@0@Z");
    auto map_set_at = resolve<FnMapSetAt>("mfc140.dll", sym);
    snprintf(sym, sizeof(sym),
             "?Lookup@CMapStringToString@@QEBAHAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AEAV23@@Z");
    auto map_lookup = resolve<FnMapLookup>("mfc140.dll", sym);
    CHECK(map_ctor && map_dtor && map_set_at && map_lookup,
          "CMapStringToString symbols resolve");
    unsigned char map_obj[96] = {};
    map_ctor(map_obj, 10);
    StrObj key{nullptr}, val{nullptr}, out{nullptr};
    ctor_a(&key, "answer");
    ctor_a(&val, "42");
    ctor_empty(&out);
    map_set_at(map_obj, &key, &val);
    CHECK(*(long long*)(map_obj + 24) == 1, "CMap m_nCount layout");
    CHECK(map_lookup(map_obj, &key, &out) == 1 &&
              strcmp(get_string(&out), "42") == 0,
          "CMapStringToString Lookup hit");
    assign(&key, "missing");
    CHECK(map_lookup(map_obj, &key, &out) == 0,
          "CMapStringToString Lookup miss FALSE");
    dtor(&key);
    dtor(&val);
    dtor(&out);
    map_dtor(map_obj);
  }

  // ---- CFile / CStdioFile / CArchive over the VFS ----
  {
    char dir_template[] = "/tmp/mfc2_test_XXXXXX";
    char* dir = mkdtemp(dir_template);
    CHECK(dir != nullptr, "mkdtemp for VFS");
    if (dir) trt_vfs_mount("z:", dir);
    typedef void*(TRT_GUEST_ABI* FnCtorObj)(void*);
    typedef void(TRT_GUEST_ABI* FnDtorObj)(void*);
    typedef int(TRT_GUEST_ABI* FnFileOpen)(void*, const char*,
                                           unsigned int, void*);
    typedef void(TRT_GUEST_ABI* FnFileWrite)(void*, const void*,
                                             unsigned int);
    typedef unsigned int(TRT_GUEST_ABI* FnFileRead)(void*, void*,
                                                    unsigned int);
    typedef unsigned long long(TRT_GUEST_ABI* FnFileSeek)(void*, long long,
                                                          unsigned int);
    typedef unsigned long long(TRT_GUEST_ABI* FnFileLen)(const void*);
    typedef void(TRT_GUEST_ABI* FnFileClose)(void*);
    auto file_ctor = resolve<FnCtorObj>("mfc140.dll", "??0CFile@@QEAA@XZ");
    auto file_dtor =
        resolve<FnDtorObj>("mfc140.dll", "??1CFile@@UEAA@XZ");
    auto file_open = resolve<FnFileOpen>(
        "mfc140.dll", "?Open@CFile@@UEAAHPEBDIPEAVCFileException@@@Z");
    auto file_write =
        resolve<FnFileWrite>("mfc140.dll", "?Write@CFile@@UEAAXPEBXI@Z");
    auto file_read =
        resolve<FnFileRead>("mfc140.dll", "?Read@CFile@@UEAAIPEAXI@Z");
    auto file_seek =
        resolve<FnFileSeek>("mfc140.dll", "?Seek@CFile@@UEAA_K_JI@Z");
    auto file_len =
        resolve<FnFileLen>("mfc140.dll", "?GetLength@CFile@@UEBA_KXZ");
    auto file_close =
        resolve<FnFileClose>("mfc140.dll", "?Close@CFile@@UEAAXXZ");
    CHECK(file_ctor && file_dtor && file_open && file_write && file_read &&
              file_seek && file_len && file_close,
          "CFile symbols resolve");
    unsigned char file_obj[128] = {};
    file_ctor(file_obj);
    // modeCreate | modeReadWrite
    CHECK(file_open(file_obj, "z:\\mfc2test.bin", 0x1000 | 2, nullptr) ==
              1,
          "CFile::Open create in VFS");
    file_write(file_obj, "hello file", 10);
    CHECK(file_len(file_obj) == 10, "CFile::GetLength");
    CHECK(file_seek(file_obj, 0, 0) == 0, "CFile::Seek begin");
    char rbuf[16] = {};
    CHECK(file_read(file_obj, rbuf, 10) == 10 &&
              strcmp(rbuf, "hello file") == 0,
          "CFile write/read round-trip");
    file_close(file_obj);
    // Missing file: FALSE + real exception cause, never fake success.
    unsigned char exc_obj[64] = {};
    CHECK(file_open(file_obj, "z:\\does-not-exist.bin", 0, exc_obj) == 0,
          "CFile::Open missing FALSE");
    CHECK(*(int*)(exc_obj + 16) == 2,
          "CFileException cause fileNotFound filled");
    file_dtor(file_obj);

    // CArchive serialization round-trip.
    typedef void*(TRT_GUEST_ABI* FnArcCtor)(void*, void*, unsigned int,
                                            unsigned int, void*);
    typedef void*(TRT_GUEST_ABI* FnArcOutInt)(void*, int);
    typedef void*(TRT_GUEST_ABI* FnArcOutStr)(void*, const StrObj*);
    typedef void*(TRT_GUEST_ABI* FnArcInInt)(void*, int*);
    typedef void*(TRT_GUEST_ABI* FnArcInStr)(void*, StrObj*);
    typedef void(TRT_GUEST_ABI* FnArcClose)(void*);
    auto arc_ctor = resolve<FnArcCtor>(
        "mfc140.dll", "??0CArchive@@QEAA@PEAVCFile@@IIPEAX@Z");
    auto arc_out_int =
        resolve<FnArcOutInt>("mfc140.dll", "??6CArchive@@QEAAAEAV0@H@Z");
    char sym[512];
    snprintf(sym, sizeof(sym),
             "??6CArchive@@QEAAAEAV0@AEBV?$CStringT@DU?$StrTraitMFC_DLL@"
             "DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z");
    auto arc_out_str = resolve<FnArcOutStr>("mfc140.dll", sym);
    auto arc_in_int =
        resolve<FnArcInInt>("mfc140.dll", "??5CArchive@@QEAAAEAV0@AEAH@Z");
    snprintf(sym, sizeof(sym),
             "??5CArchive@@QEAAAEAV0@AEAV?$CStringT@DU?$StrTraitMFC_DLL@"
             "DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z");
    auto arc_in_str = resolve<FnArcInStr>("mfc140.dll", sym);
    auto arc_close =
        resolve<FnArcClose>("mfc140.dll", "?Close@CArchive@@QEAAXXZ");
    CHECK(arc_ctor && arc_out_int && arc_out_str && arc_in_int &&
              arc_in_str && arc_close,
          "CArchive symbols resolve");
    unsigned char file2[128] = {};
    file_ctor(file2);
    CHECK(file_open(file2, "z:\\mfc2arc.bin", 0x1000 | 2, nullptr) == 1,
          "CArchive backing file open (store)");
    unsigned char arc_obj[128] = {};
    arc_ctor(arc_obj, file2, 0, 4096, nullptr);  // store
    StrObj payload{nullptr};
    ctor_a(&payload, "serialized!");
    arc_out_int(arc_obj, 12345);
    arc_out_str(arc_obj, &payload);
    arc_close(arc_obj);
    file_close(file2);
    CHECK(file_open(file2, "z:\\mfc2arc.bin", 0, nullptr) == 1,
          "CArchive backing file open (load)");
    unsigned char arc2[128] = {};
    arc_ctor(arc2, file2, 1, 4096, nullptr);  // load
    int loaded_int = 0;
    StrObj loaded_str{nullptr};
    ctor_empty(&loaded_str);
    arc_in_int(arc2, &loaded_int);
    arc_in_str(arc2, &loaded_str);
    CHECK(loaded_int == 12345, "CArchive int round-trip");
    CHECK(strcmp(get_string(&loaded_str), "serialized!") == 0,
          "CArchive CString round-trip");
    arc_close(arc2);
    file_close(file2);
    file_dtor(file2);
    dtor(&payload);
    dtor(&loaded_str);

    // CStdioFile text round-trip.
    typedef void(TRT_GUEST_ABI* FnWriteString)(void*, const char*);
    typedef int(TRT_GUEST_ABI* FnReadString)(void*, StrObj*);
    auto stdio_ctor =
        resolve<FnCtorObj>("mfc140.dll", "??0CStdioFile@@QEAA@XZ");
    auto stdio_open = resolve<FnFileOpen>(
        "mfc140.dll",
        "?Open@CStdioFile@@UEAAHPEBDIPEAVCFileException@@@Z");
    auto stdio_write = resolve<FnWriteString>(
        "mfc140.dll", "?WriteString@CStdioFile@@UEAAXPEBD@Z");
    snprintf(sym, sizeof(sym),
             "?ReadString@CStdioFile@@UEAAHAEAV?$CStringT@DU?"
             "$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z");
    auto stdio_read = resolve<FnReadString>("mfc140.dll", sym);
    CHECK(stdio_ctor && stdio_open && stdio_write && stdio_read,
          "CStdioFile symbols resolve");
    unsigned char stdio_obj[128] = {};
    stdio_ctor(stdio_obj);
    CHECK(stdio_open(stdio_obj, "z:\\mfc2text.txt", 0x1000 | 1, nullptr) ==
              1,
          "CStdioFile::Open create");
    stdio_write(stdio_obj, "line one\n");
    file_close(stdio_obj);
    CHECK(stdio_open(stdio_obj, "z:\\mfc2text.txt", 0, nullptr) == 1,
          "CStdioFile::Open read");
    StrObj line{nullptr};
    ctor_empty(&line);
    CHECK(stdio_read(stdio_obj, &line) == 1 &&
              strcmp(get_string(&line), "line one") == 0,
          "CStdioFile ReadString round-trip");
    CHECK(stdio_read(stdio_obj, &line) == 0,
          "CStdioFile ReadString EOF FALSE");
    dtor(&line);
    file_close(stdio_obj);
    file_dtor(stdio_obj);
  }

  // ---- CObject runtime class + CException + Afx honesty ----
  {
    typedef void*(TRT_GUEST_ABI* FnCtorObj)(void*);
    typedef void*(TRT_GUEST_ABI* FnGetRtc)(const void*);
    typedef int(TRT_GUEST_ABI* FnIsKindOf)(const void*, const void*);
    typedef void*(TRT_GUEST_ABI* FnFileExcCtor)(void*, int, int,
                                                const char*);
    typedef int(TRT_GUEST_ABI* FnGetErrMsg)(void*, char*, unsigned int,
                                            unsigned int*);
    typedef void*(TRT_GUEST_ABI* FnAfxGetMainWnd)();
    auto file_ctor = resolve<FnCtorObj>("mfc140.dll", "??0CFile@@QEAA@XZ");
    auto get_rtc = resolve<FnGetRtc>(
        "mfc140.dll", "?GetRuntimeClass@CObject@@UEBAPEAUCRuntimeClass@@XZ");
    auto is_kind_of = resolve<FnIsKindOf>(
        "mfc140.dll", "?IsKindOf@CObject@@QEBAHPEBUCRuntimeClass@@@Z");
    auto fileexc_ctor = resolve<FnFileExcCtor>(
        "mfc140.dll", "??0CFileException@@QEAA@HJPEBD@Z");
    auto get_err_msg = resolve<FnGetErrMsg>(
        "mfc140.dll",
        "?GetErrorMessage@CFileException@@UEAAHPEADIPEAI@Z");
    auto afx_get_main_wnd =
        resolve<FnAfxGetMainWnd>("mfc140u.dll", "?AfxGetMainWnd@@YAPEAVCWnd@@XZ");
    CHECK(file_ctor && get_rtc && is_kind_of && fileexc_ctor &&
              get_err_msg && afx_get_main_wnd,
          "CObject/CException/Afx symbols resolve");
    unsigned char file_obj[128] = {};
    file_ctor(file_obj);
    void* rtc = get_rtc(file_obj);
    CHECK(rtc != nullptr && strcmp(*(const char**)rtc, "CFile") == 0,
          "CFile runtime class name");
    CHECK(is_kind_of(file_obj, rtc) == 1, "IsKindOf own class");
    unsigned char exc_obj[64] = {};
    fileexc_ctor(exc_obj, 2, 2, "z:\\nope.bin");
    char msg[256] = {};
    CHECK(get_err_msg(exc_obj, msg, sizeof(msg), nullptr) == 1 &&
              strstr(msg, "could not be located") != nullptr,
          "CFileException::GetErrorMessage real text");
    CHECK(afx_get_main_wnd() == nullptr,
          "AfxGetMainWnd NULL (no fake HWND)");
  }

  // ---- arity: every registered symbol in the three modules answers ----
  int total = trt_module_export_count();
  int ours = 0, gaps = 0;
  for (int i = 0; i < total; ++i) {
    char mod[128], sym[512];
    int icls = 0, route = 0;
    if (!trt_module_export_at(i, mod, sizeof(mod), sym, sizeof(sym), &icls,
                              &route))
      continue;
    if (strcmp(mod, "mfc140.dll") != 0 && strcmp(mod, "mfc140u.dll") != 0 &&
        strcmp(mod, "atl140.dll") != 0)
      continue;
    ++ours;
    if (trt_abi_arg_count(mod, sym) < 0) {
      if (gaps < 10) printf("ARITY GAP %s!%s\n", mod, sym);
      ++gaps;
    }
  }
  printf("mfc/atl exports=%d arity_gaps=%d\n", ours, gaps);
  CHECK(ours > 700, "registered surface present");
  CHECK(gaps == 0, "arity gaps = 0");

  printf("test_mfc: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
