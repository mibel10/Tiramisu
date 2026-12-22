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
