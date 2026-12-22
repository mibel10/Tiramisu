// tiramisu/tests/test_com.cpp
// Offline checks for the Wine COM/OLE port (bridge_ole.cpp,
// bridge_sys_extras.cpp rpcrt4/propsys, bridge_winrt.cpp combase):
// VARIANT deep copy/clear (D-11/M-54), SafeArray element sizes + deep
// copy/destroy/redim, PropVariant deep copy + PropVariantTo* converters,
// CoInitializeEx apartment rules (M-53), CoTaskMemSize (M-51),
// CoGetClassObject returning a real IClassFactory (M-52), real v4 GUIDs,
// the rpcrt4 UUID family, and msvbvm60 BSTR length helpers.
// Functions are resolved through the module tables (trt_resolve_export),
// which also proves registration. Fake IUnknown/IRecordInfo vtables are
// declared ms_abi so trt_call_guest delivers args correctly on Linux.
#include "../src/trt/bridge_ole.h"
#include "../src/trt/bridge_sys_extras.h"
#include "../src/trt/bridge_winrt.h"
#include "../src/trt/trt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                             \
  do {                                                                \
    ++checks;                                                         \
    if (cond) {                                                       \
      printf("PASS %s\n", what);                                      \
    } else {                                                          \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);          \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

constexpr i32 kS_OK = 0;
constexpr i32 kS_FALSE = 1;
constexpr i32 kEInvalidArg = (i32)0x80070057u;
constexpr i32 kENoInterface = (i32)0x80004002u;
constexpr i32 kRegdbEClassNotReg = (i32)0x80040154u;
constexpr i32 kDispEBadVartype = (i32)0x80020008u;
constexpr i32 kDispETypeMismatch = (i32)0x80020005u;
constexpr i32 kRpcEChangedMode = (i32)0x80010106u;
constexpr u16 kVtI4 = 3;
constexpr u16 kVtBstr = 8;
constexpr u16 kVtBool = 11;
constexpr u16 kVtVariant = 12;
constexpr u16 kVtRecord = 36;
constexpr u16 kVtVector = 0x1000;
constexpr u16 kVtArray = 0x2000;
constexpr u16 kVtByref = 0x4000;

// --- resolve helpers -------------------------------------------------------
template <typename Fn>
static Fn resolve(const char* module, const char* symbol) {
  return (Fn)trt_resolve_export(module, symbol, 0);
}

// R8 rpcrt4 raise-path probe: catches only our RPC statuses.
extern "C" void* TRT_STDCALL trt_AddVectoredExceptionHandler(u32 first,
                                                              void* handler);
extern "C" u32 TRT_STDCALL trt_RemoveVectoredExceptionHandler(void* handle);
static u32 g_rpc_caught_code = 0;
static i32 TRT_GUEST_ABI rpc_test_veh(void* ep) {
  void* record = ep ? *(void**)ep : nullptr;
  u32 code = record ? *(u32*)record : 0;
  if (code == 1722 || code == 1764) {
    g_rpc_caught_code = code;
    return -1;  // EXCEPTION_CONTINUE_EXECUTION
  }
  return 0;  // EXCEPTION_CONTINUE_SEARCH: never swallow real faults
}

// --- fake IUnknown (counts AddRef/Release, answers QI for IUnknown) --------
static const u8 kIidIUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                    0xC0, 0, 0, 0, 0, 0, 0, 0x46};
static const u8 kIidIClassFactory[16] = {1, 0, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
static int g_addref_calls = 0;
static int g_release_calls = 0;
static i32 TRT_GUEST_ABI fake_qi(void* self, const void* iid, void** out) {
  if (!self || !iid || !out) return kEInvalidArg;
  *out = nullptr;
  if (memcmp(iid, kIidIUnknown, 16) == 0) {
    *out = self;
    return kS_OK;
  }
  return kENoInterface;
}
static u32 TRT_GUEST_ABI fake_addref(void* self) {
  (void)self;
  return (u32)++g_addref_calls;
}
static u32 TRT_GUEST_ABI fake_release(void* self) {
  (void)self;
  return (u32)++g_release_calls;
}
static void* g_fake_vtbl[3] = {(void*)&fake_qi, (void*)&fake_addref,
                               (void*)&fake_release};
struct fake_unk {
  void** vtbl;
  u32 ref;
};

// --- fake object with correct COM refcounting (QI AddRefs) -----------------
// Two interfaces: IUnknown and a custom IID, same pointer (identity).
static const u8 kIidCustom[16] = {0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x33,
                                  0x33, 0x44, 0x44, 0x55, 0x55, 0x55, 0x55,
                                  0x55, 0x55};
static const u8 kIidBad[16] = {0x99, 0x99, 0x99, 0x99, 0x88, 0x88, 0x77, 0x77,
                               0x66, 0x66, 0x55, 0x55, 0x44, 0x44, 0x33, 0x33};
struct fake2 {
  void** vtbl;
  i32 ref;
};
static u32 TRT_GUEST_ABI fake2_addref(void* self) {
  return (u32)++((fake2*)self)->ref;
}
static u32 TRT_GUEST_ABI fake2_release(void* self) {
  return (u32)--((fake2*)self)->ref;
}
static i32 TRT_GUEST_ABI fake2_qi(void* self, const void* iid, void** out) {
  if (!out) return kEInvalidArg;
  *out = nullptr;
  if (iid && (memcmp(iid, kIidIUnknown, 16) == 0 ||
              memcmp(iid, kIidCustom, 16) == 0)) {
    fake2_addref(self);
    *out = self;
    return kS_OK;
  }
  return kENoInterface;
}
static void* g_fake2_vtbl[3] = {(void*)&fake2_qi, (void*)&fake2_addref,
                                (void*)&fake2_release};

// --- fake IRecordInfo (Wine recinfo.c vtable order) ------------------------
static u32 g_rec_size = 8;
static int g_rec_clear_calls = 0;
static int g_rec_copy_calls = 0;
static int g_rec_addref_calls = 0;
static int g_rec_release_calls = 0;
static i32 TRT_GUEST_ABI rec_qi(void* self, const void* iid, void** out) {
  return fake_qi(self, iid, out);
}
static u32 TRT_GUEST_ABI rec_addref(void* self) {
  (void)self;
  return (u32)++g_rec_addref_calls;
}
static u32 TRT_GUEST_ABI rec_release(void* self) {
  (void)self;
  return (u32)++g_rec_release_calls;
}
static i32 TRT_GUEST_ABI rec_init(void* self, void* rec) {
  (void)self;
  if (rec) memset(rec, 0, g_rec_size);
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_clear(void* self, void* rec) {
  (void)self;
  ++g_rec_clear_calls;
  if (rec) memset(rec, 0, g_rec_size);
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_copy(void* self, const void* src, void* dst) {
  (void)self;
  ++g_rec_copy_calls;
  if (src && dst) memcpy(dst, src, g_rec_size);
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_getguid(void* self, void* guid) {
  (void)self;
  if (guid) memset(guid, 0, 16);
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_getname(void* self, u16** name) {
  (void)self;
  if (name) *name = nullptr;
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_getsize(void* self, u32* size) {
  (void)self;
  if (size) *size = g_rec_size;
  return kS_OK;
}
static void* g_rec_vtbl[9] = {(void*)&rec_qi,     (void*)&rec_addref,
                              (void*)&rec_release, (void*)&rec_init,
                              (void*)&rec_clear,  (void*)&rec_copy,
                              (void*)&rec_getguid, (void*)&rec_getname,
                              (void*)&rec_getsize};
struct fake_recinfo {
  void** vtbl;
  u32 ref;
};

// --- fake ITypeInfo for the Disp* helpers (audit fix 15) -------------------
// ITypeInfo vtable: IUnknown 0-2, then GetTypeAttr..GetImplTypeFlags 3-9,
// GetIDsOfNames 10, Invoke 11. Only the two Disp slots are real here.
static int g_ti_getids_calls = 0;
static int g_ti_invoke_calls = 0;
static void* g_ti_invoke_instance = nullptr;
static i32 g_ti_invoke_dispid = 0;
static u16 g_ti_invoke_flags = 0;
static void* g_ti_invoke_params = nullptr;
static i32 TRT_GUEST_ABI ti_get_ids(void* self, void* names, u32 c_names,
                                    i32* dispids) {
  (void)self;
  ++g_ti_getids_calls;
  if (!names || !dispids) return kEInvalidArg;
  for (u32 i = 0; i < c_names; ++i) dispids[i] = (i32)(7 + i);
  return kS_OK;
}
static i32 TRT_GUEST_ABI ti_invoke(void* self, void* instance, i32 dispid,
                                   u16 flags, void* params, void* result,
                                   void* excep, u32* arg_err) {
  (void)self; (void)result; (void)excep; (void)arg_err;
  ++g_ti_invoke_calls;
  g_ti_invoke_instance = instance;
  g_ti_invoke_dispid = dispid;
  g_ti_invoke_flags = flags;
  g_ti_invoke_params = params;
  return kS_FALSE;
}
static i32 TRT_GUEST_ABI ti_notimpl(void* self) {
  (void)self;
  return (i32)0x80004001u;  // E_NOTIMPL
}
static void* g_ti_vtbl[12] = {
    (void*)&fake_qi,    (void*)&fake_addref, (void*)&fake_release,
    (void*)&ti_notimpl, (void*)&ti_notimpl,  (void*)&ti_notimpl,
    (void*)&ti_notimpl, (void*)&ti_notimpl,  (void*)&ti_notimpl,
    (void*)&ti_notimpl, (void*)&ti_get_ids,  (void*)&ti_invoke,
};
struct fake_typeinfo {
  void** vtbl;
  u32 ref;
};
static fake_typeinfo g_fake_ti = {g_ti_vtbl, 1};
// Distinct targets for the exact-vs-case-insensitive symbol probe.
static int TRT_GUEST_ABI case_probe_upper() { return 1; }
static int TRT_GUEST_ABI case_probe_lower() { return 2; }

// --- CLSID personality factory for the CoGetClassObject test ---------------
static fake_unk g_test_obj = {g_fake_vtbl, 1};
static int test_factory(const void* iid, void** out, void* user) {
  (void)user;
  if (!iid || !out) return kEInvalidArg;
  *out = nullptr;
  if (memcmp(iid, kIidIUnknown, 16) == 0) {
    fake_addref(&g_test_obj);
    *out = &g_test_obj;
    return kS_OK;
  }
  return kENoInterface;
}
static const u8 kTestClsid[16] = {0x78, 0x56, 0x34, 0x12, 0x34, 0x12, 0x34,
                                  0x12, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc,
                                  0xde, 0xf0};

// --- helpers ---------------------------------------------------------------
static void wide_from_ascii(const char* s, u16* out, u32 cap) {
  u32 i = 0;
  for (; s[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)s[i];
  out[i] = 0;
}
static bool wide_eq_ascii(const u16* w, const char* s) {
  if (!w) return !s || !*s;
  u32 i = 0;
  for (;; ++i) {
    if (w[i] != (u16)(u8)s[i]) return false;
    if (!s[i]) return true;
  }
}
static u16 vt_of(const void* v) { return *(const u16*)v; }
static void* data_of(void* v) { return *(void**)((u8*)v + 8); }
static const void* cdata_of(const void* v) {
  return *(const void* const*)((const u8*)v + 8);
}

int main() {
  CHECK(trt_bridge_register_ole() == 0, "register ole32+oleaut32");
  CHECK(trt_bridge_register_sys_extras() == 0, "register sys_extras");
  CHECK(trt_bridge_register_winrt() == 0, "register winrt/combase");

  // Resolve everything through the tables (proves registration).
  using VariantInitFn = void (TRT_GUEST_ABI*)(void*);
  using VariantClearFn = i32 (TRT_GUEST_ABI*)(void*);
  using VariantCopyFn = i32 (TRT_GUEST_ABI*)(void*, const void*);
  using VariantCopyIndFn = i32 (TRT_GUEST_ABI*)(void*, const void*);
  using VariantChangeTypeFn =
      i32 (TRT_GUEST_ABI*)(void*, const void*, u16, u16);
  using SysAllocStringLenFn = u16* (TRT_GUEST_ABI*)(const u16*, u32);
  using SysFreeStringFn = void (TRT_GUEST_ABI*)(u16*);
  using SysStringLenFn = u32 (TRT_GUEST_ABI*)(const u16*);
  using SysStringByteLenFn = u32 (TRT_GUEST_ABI*)(const u16*);
  using SysAllocStringByteLenFn = u16* (TRT_GUEST_ABI*)(const char*, u32);
  using SACreateVectorFn = u16* (TRT_GUEST_ABI*)(u32, u32, u32);
  using SACreateFn = u16* (TRT_GUEST_ABI*)(u32, u32, const void*);
  using SADestroyFn = i32 (TRT_GUEST_ABI*)(u16*);
  using SADestroyDataFn = i32 (TRT_GUEST_ABI*)(u16*);
  using SARedimFn = i32 (TRT_GUEST_ABI*)(u16*, const void*);
  using SACopyFn = i32 (TRT_GUEST_ABI*)(u16*, u16**);
  using SACopyDataFn = i32 (TRT_GUEST_ABI*)(u16*, u16*);
  using SAGetVartypeFn = i32 (TRT_GUEST_ABI*)(u16*, u16*);
  using SAGetElementFn = i32 (TRT_GUEST_ABI*)(u16*, const i32*, void*);
  using SAPutElementFn = i32 (TRT_GUEST_ABI*)(u16*, const i32*, const void*);
  using SAGetUBoundFn = i32 (TRT_GUEST_ABI*)(u16*, u32, i32*);
  using CoTaskMemAllocFn = void* (TRT_GUEST_ABI*)(u32);
  using CoTaskMemReallocFn = void* (TRT_GUEST_ABI*)(void*, u32);
  using CoTaskMemFreeFn = void (TRT_GUEST_ABI*)(void*);
  using CoTaskMemSizeFn = u32 (TRT_GUEST_ABI*)(void*);
  using CoInitExFn = i32 (TRT_GUEST_ABI*)(void*, u32);
  using CoInitFn = i32 (TRT_GUEST_ABI*)(void*);
  using CoUninitFn = void (TRT_GUEST_ABI*)();
  using CoGetClassObjectFn = i32 (TRT_GUEST_ABI*)(const void*, u32, void*,
                                                  const void*, void**);
  using CoCreateGuidFn = i32 (TRT_GUEST_ABI*)(void*);
  using PVInitFn = void (TRT_GUEST_ABI*)(void*);
  using PVClearFn = i32 (TRT_GUEST_ABI*)(void*);
  using PVCopyFn = i32 (TRT_GUEST_ABI*)(void*, const void*);
  using PVToU32Fn = i32 (TRT_GUEST_ABI*)(const void*, u32*);
  using PVToI32Fn = i32 (TRT_GUEST_ABI*)(const void*, i32*);
  using PVToDoubleFn = i32 (TRT_GUEST_ABI*)(const void*, double*);
  using PVToBoolFn = i32 (TRT_GUEST_ABI*)(const void*, i32*);
  using PVToStringFn = i32 (TRT_GUEST_ABI*)(const void*, u16*, u32);
  using PVToBSTRFn = i32 (TRT_GUEST_ABI*)(const void*, u16**);

  auto VariantInit = resolve<VariantInitFn>("oleaut32.dll", "VariantInit");
  auto VariantClear = resolve<VariantClearFn>("oleaut32.dll", "VariantClear");
  auto VariantCopy = resolve<VariantCopyFn>("oleaut32.dll", "VariantCopy");
  auto VariantCopyInd =
      resolve<VariantCopyIndFn>("oleaut32.dll", "VariantCopyInd");
  auto VariantChangeType = resolve<VariantChangeTypeFn>(
      "oleaut32.dll", "VariantChangeType");
  auto SysAllocStringLen =
      resolve<SysAllocStringLenFn>("oleaut32.dll", "SysAllocStringLen");
  auto SysFreeString = resolve<SysFreeStringFn>("oleaut32.dll", "SysFreeString");
  auto SysStringLen = resolve<SysStringLenFn>("oleaut32.dll", "SysStringLen");
  auto SysStringByteLen =
      resolve<SysStringByteLenFn>("oleaut32.dll", "SysStringByteLen");
  auto SysAllocStringByteLen = resolve<SysAllocStringByteLenFn>(
      "oleaut32.dll", "SysAllocStringByteLen");
  auto SACreateVector =
      resolve<SACreateVectorFn>("oleaut32.dll", "SafeArrayCreateVector");
  auto SACreate = resolve<SACreateFn>("oleaut32.dll", "SafeArrayCreate");
  auto SADestroy = resolve<SADestroyFn>("oleaut32.dll", "SafeArrayDestroy");
  auto SADestroyData =
      resolve<SADestroyDataFn>("oleaut32.dll", "SafeArrayDestroyData");
  auto SARedim = resolve<SARedimFn>("oleaut32.dll", "SafeArrayRedim");
  auto SACopy = resolve<SACopyFn>("oleaut32.dll", "SafeArrayCopy");
  auto SACopyData = resolve<SACopyDataFn>("oleaut32.dll", "SafeArrayCopyData");
  auto SAGetVartype =
      resolve<SAGetVartypeFn>("oleaut32.dll", "SafeArrayGetVartype");
  auto SAGetElement =
      resolve<SAGetElementFn>("oleaut32.dll", "SafeArrayGetElement");
  auto SAPutElement =
      resolve<SAPutElementFn>("oleaut32.dll", "SafeArrayPutElement");
  auto SAGetUBound = resolve<SAGetUBoundFn>("oleaut32.dll", "SafeArrayGetUBound");
  auto CoTaskMemAlloc = resolve<CoTaskMemAllocFn>("ole32.dll", "CoTaskMemAlloc");
  auto CoTaskMemRealloc =
      resolve<CoTaskMemReallocFn>("ole32.dll", "CoTaskMemRealloc");
  auto CoTaskMemFree = resolve<CoTaskMemFreeFn>("ole32.dll", "CoTaskMemFree");
  auto CoTaskMemSize = resolve<CoTaskMemSizeFn>("ole32.dll", "CoTaskMemSize");
  auto CoInitializeEx = resolve<CoInitExFn>("ole32.dll", "CoInitializeEx");
  auto CoInitialize = resolve<CoInitFn>("combase.dll", "CoInitialize");
  auto CoUninitialize = resolve<CoUninitFn>("ole32.dll", "CoUninitialize");
  auto CoGetClassObject =
      resolve<CoGetClassObjectFn>("ole32.dll", "CoGetClassObject");
  auto CoCreateGuid = resolve<CoCreateGuidFn>("ole32.dll", "CoCreateGuid");
  auto PVInit = resolve<PVInitFn>("ole32.dll", "PropVariantInit");
  auto PVClear = resolve<PVClearFn>("propsys.dll", "PropVariantClear");
  auto PVCopy = resolve<PVCopyFn>("ole32.dll", "PropVariantCopy");
  auto PVToU32 = resolve<PVToU32Fn>("propsys.dll", "PropVariantToUInt32");
  auto PVToI32 = resolve<PVToI32Fn>("propsys.dll", "PropVariantToInt32");
  auto PVToDouble = resolve<PVToDoubleFn>("propsys.dll", "PropVariantToDouble");
  auto PVToBool = resolve<PVToBoolFn>("propsys.dll", "PropVariantToBoolean");
  auto PVToString = resolve<PVToStringFn>("propsys.dll", "PropVariantToString");
  auto PVToBSTR = resolve<PVToBSTRFn>("propsys.dll", "PropVariantToBSTR");

  CHECK(VariantInit && VariantClear && VariantCopy && VariantCopyInd &&
            VariantChangeType && SysAllocStringLen && SysFreeString &&
            SysStringLen && SysStringByteLen && SysAllocStringByteLen,
        "resolve oleaut32 fns");
  CHECK(SACreateVector && SACreate && SADestroy && SADestroyData && SARedim &&
            SACopy && SACopyData && SAGetVartype && SAGetElement &&
            SAPutElement && SAGetUBound,
        "resolve safearray fns");
  CHECK(CoTaskMemAlloc && CoTaskMemRealloc && CoTaskMemFree && CoTaskMemSize &&
            CoInitializeEx && CoInitialize && CoUninitialize &&
            CoGetClassObject && CoCreateGuid,
        "resolve ole32/combase fns");
  CHECK(PVInit && PVClear && PVCopy && PVToU32 && PVToI32 && PVToDouble &&
            PVToBool && PVToString && PVToBSTR,
        "resolve propvariant fns");
  // Ordinal resolution (VariantCopyInd #11, SafeArrayCopy #27, ...).
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 11) != nullptr,
        "resolve oleaut32 ordinal 11 (VariantCopyInd)");
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 27) != nullptr,
        "resolve oleaut32 ordinal 27 (SafeArrayCopy)");
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 39) != nullptr,
        "resolve oleaut32 ordinal 39 (SafeArrayDestroyData)");
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 40) != nullptr,
        "resolve oleaut32 ordinal 40 (SafeArrayRedim)");
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 412) != nullptr,
        "resolve oleaut32 ordinal 412 (SafeArrayCopyData)");

  // --- VARIANT: Init zeroes all 24 bytes (old code zeroed 16) ------------
  {
    u8 buf[24];
    memset(buf, 0xFF, sizeof(buf));
    VariantInit(buf);
    bool all_zero = true;
    for (int i = 0; i < 24; ++i)
      if (buf[i]) all_zero = false;
    CHECK(all_zero, "VariantInit zeroes 24 bytes incl pRecInfo");
  }

  // --- VARIANT: BSTR deep copy (D-11 regression) --------------------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    u16 hi[3];
    wide_from_ascii("hi", hi, 3);
    u16* b = SysAllocStringLen(hi, 2);
    *(u16*)src = kVtBstr;
    *(void**)(src + 8) = b;
    CHECK(VariantCopy(dst, src) == kS_OK, "VariantCopy BSTR ok");
    CHECK(vt_of(dst) == kVtBstr, "VariantCopy BSTR vt");
    CHECK(data_of(dst) != data_of(src), "VariantCopy BSTR is a new alloc");
    CHECK(wide_eq_ascii((u16*)data_of(dst), "hi"),
          "VariantCopy BSTR content");
    // Clearing the source must not invalidate the copy (old code shared
    // the pointer, so this freed the copy's BSTR too).
    CHECK(VariantClear(src) == kS_OK, "VariantClear src BSTR ok");
    CHECK(vt_of(src) == 0, "VariantClear src vt empty");
    CHECK(wide_eq_ascii((u16*)data_of(dst), "hi"),
          "VariantCopy BSTR survives source clear");
    CHECK(SysStringLen((u16*)data_of(dst)) == 2, "copy BSTR len 2");
    CHECK(VariantClear(dst) == kS_OK, "VariantClear dst BSTR ok");
    CHECK(vt_of(dst) == 0, "VariantClear dst vt empty");
  }

  // --- VARIANT: interface AddRef on copy, Release on clear ---------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    fake_unk obj = {g_fake_vtbl, 1};
    *(u16*)src = 13;  // VT_UNKNOWN
    *(void**)(src + 8) = &obj;
    int before_addref = g_addref_calls;
    CHECK(VariantCopy(dst, src) == kS_OK, "VariantCopy IUnknown ok");
    CHECK(g_addref_calls == before_addref + 1, "VariantCopy AddRefs iface");
    int before_release = g_release_calls;
    CHECK(VariantClear(dst) == kS_OK, "VariantClear IUnknown ok");
    CHECK(g_release_calls == before_release + 1,
          "VariantClear Releases iface");
    CHECK(VariantClear(src) == kS_OK, "VariantClear src IUnknown ok");
    CHECK(g_release_calls == before_release + 2,
          "VariantClear src Releases iface");
  }

  // --- VARIANT: byref dereference (VariantCopyInd) ------------------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    i32 val = 42;
    *(u16*)src = (u16)(kVtByref | kVtI4);
    *(void**)(src + 8) = &val;
    CHECK(VariantCopyInd(dst, src) == kS_OK, "VariantCopyInd byref I4 ok");
    CHECK(vt_of(dst) == kVtI4, "VariantCopyInd byref I4 vt");
    CHECK(*(i32*)((u8*)dst + 8) == 42, "VariantCopyInd byref I4 value");
    // Byref to a whole VARIANT recurses.
    u8 inner[24] = {};
    u8 outer[24] = {};
    u8 dst2[24] = {};
    *(u16*)inner = kVtI4;
    *(i32*)((u8*)inner + 8) = 7;
    *(u16*)outer = (u16)(kVtByref | kVtVariant);
    *(void**)(outer + 8) = inner;
    CHECK(VariantCopyInd(dst2, outer) == kS_OK,
          "VariantCopyInd byref VARIANT ok");
    CHECK(vt_of(dst2) == kVtI4 && *(i32*)((u8*)dst2 + 8) == 7,
          "VariantCopyInd byref VARIANT value");
  }

  // --- VARIANT: invalid types are rejected, self-copy is a no-op ----------
  {
    u8 bad[24] = {};
    u8 dst[24] = {};
    *(u16*)bad = 0x00FF;  // unknown base type
    CHECK(VariantCopy(dst, bad) == kDispEBadVartype,
          "VariantCopy rejects unknown vt");
    *(u16*)bad = 0x48;  // VT_CLSID
    CHECK(VariantCopy(dst, bad) == kDispEBadVartype,
          "VariantCopy rejects VT_CLSID");
    u8 v[24] = {};
    *(u16*)v = kVtI4;
    *(i32*)((u8*)v + 8) = 5;
    CHECK(VariantCopy(v, v) == kS_OK, "VariantCopy self ok");
    CHECK(*(i32*)((u8*)v + 8) == 5, "VariantCopy self keeps value");
    CHECK(VariantClear(nullptr) == kS_OK, "VariantClear null ok");
    CHECK(VariantCopy(nullptr, v) == kEInvalidArg,
          "VariantCopy null dst invalid");
  }

  // --- VARIANT: VT_RECORD via IRecordInfo ---------------------------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    fake_recinfo info = {g_rec_vtbl, 1};
    void* rec = CoTaskMemAlloc(8);
    memset(rec, 0xAB, 8);
    *(u16*)src = kVtRecord;
    *(void**)(src + 8) = rec;
    *(void**)(src + 16) = &info;
    int before_copy = g_rec_copy_calls;
    int before_addref = g_rec_addref_calls;
    CHECK(VariantCopy(dst, src) == kS_OK, "VariantCopy RECORD ok");
    CHECK(g_rec_copy_calls == before_copy + 1, "VariantCopy RECORD copies");
    CHECK(g_rec_addref_calls == before_addref + 1,
          "VariantCopy RECORD AddRefs info");
    CHECK(data_of(dst) != data_of(src), "VariantCopy RECORD new alloc");
    CHECK(memcmp(data_of(dst), data_of(src), 8) == 0,
          "VariantCopy RECORD content");
    int before_clear = g_rec_clear_calls;
    int before_rel = g_rec_release_calls;
    CHECK(VariantClear(dst) == kS_OK, "VariantClear RECORD ok");
    CHECK(g_rec_clear_calls == before_clear + 1,
          "VariantClear RECORD calls RecordClear");
    CHECK(g_rec_release_calls == before_rel + 1,
          "VariantClear RECORD Releases info");
    CHECK(VariantClear(src) == kS_OK, "VariantClear src RECORD ok");
    CoTaskMemFree(rec);
    CoTaskMemFree(data_of(dst));
  }

  // --- VariantChangeType same-type path ------------------------------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    *(u16*)src = kVtI4;
    *(i32*)((u8*)src + 8) = 42;
    CHECK(VariantChangeType(dst, src, 0, kVtI4) == kS_OK,
          "VariantChangeType same-type ok");
    CHECK(vt_of(dst) == kVtI4 && *(i32*)((u8*)dst + 8) == 42,
          "VariantChangeType same-type value");
  }

  // --- SafeArray: element sizes, vartype, get/put --------------------------
  {
    u16* sa = SACreateVector(3 /* VT_I4 */, 0, 3);
    CHECK(sa != nullptr, "SafeArrayCreateVector I4 ok");
    u16 vt = 0;
    CHECK(SAGetVartype(sa, &vt) == kS_OK && vt == 3,
          "SafeArrayGetVartype answers I4 (not always VARIANT)");
    i32 ub = -1;
    CHECK(SAGetUBound(sa, 1, &ub) == kS_OK && ub == 2,
          "SafeArrayGetUBound 2");
    for (i32 i = 0; i < 3; ++i) {
      i32 val = (i + 1) * 10;
      CHECK(SAPutElement(sa, &i, &val) == kS_OK, "SafeArrayPutElement I4");
    }
    for (i32 i = 0; i < 3; ++i) {
      i32 got = 0;
      CHECK(SAGetElement(sa, &i, &got) == kS_OK &&
                got == (i + 1) * 10,
            "SafeArrayGetElement I4");
    }
    CHECK(SADestroy(sa) == kS_OK, "SafeArrayDestroy I4 ok");

    // VT_VARIANT elements are 24 bytes (old table used 4, corrupting).
    u16* sav = SACreateVector(kVtVariant, 0, 2);
    CHECK(sav != nullptr, "SafeArrayCreateVector VARIANT ok");
    u8 el0[24] = {};
    u8 el1[24] = {};
    *(u16*)el0 = kVtI4;
    *(i32*)(el0 + 8) = 111;
    *(u16*)el1 = kVtI4;
    *(i32*)(el1 + 8) = 222;
    i32 idx0 = 0, idx1 = 1;
    CHECK(SAPutElement(sav, &idx0, el0) == kS_OK, "SafeArrayPut VARIANT 0");
    CHECK(SAPutElement(sav, &idx1, el1) == kS_OK, "SafeArrayPut VARIANT 1");
    u8 got0[24] = {};
    u8 got1[24] = {};
    CHECK(SAGetElement(sav, &idx0, got0) == kS_OK &&
              vt_of(got0) == kVtI4 && *(i32*)(got0 + 8) == 111,
          "SafeArrayGet VARIANT 0");
    CHECK(SAGetElement(sav, &idx1, got1) == kS_OK &&
              vt_of(got1) == kVtI4 && *(i32*)(got1 + 8) == 222,
          "SafeArrayGet VARIANT 1 (24-byte stride)");
    CHECK(SADestroy(sav) == kS_OK, "SafeArrayDestroy VARIANT ok");

    // Invalid element type -> NULL (old code built a 4-byte-stride array).
    CHECK(SACreateVector(0 /* VT_EMPTY */, 0, 3) == nullptr,
          "SafeArrayCreateVector VT_EMPTY null");
    CHECK(SACreateVector(kVtRecord, 0, 3) == nullptr,
          "SafeArrayCreateVector VT_RECORD null");

    // Descriptor form.
    struct {
      u32 cElements;
      i32 lLbound;
    } bound = {4, 1};
    u16* sad = SACreate(3, 1, &bound);
    CHECK(sad != nullptr, "SafeArrayCreate descriptor ok");
    i32 ub2 = -1;
    CHECK(SAGetUBound(sad, 1, &ub2) == kS_OK && ub2 == 4,
          "SafeArrayCreate lower bound 1 ubound 4");
    CHECK(SADestroy(sad) == kS_OK, "SafeArrayDestroy descriptor ok");
  }

  // --- SafeArray: BSTR deep copy on get/put --------------------------------
  {
    u16* sa = SACreateVector(kVtBstr, 0, 2);
    CHECK(sa != nullptr, "SafeArrayCreateVector BSTR ok");
    u16 w0[4], w1[4];
    wide_from_ascii("one", w0, 4);
    wide_from_ascii("two", w1, 4);
    u16* b0 = SysAllocStringLen(w0, 3);
    u16* b1 = SysAllocStringLen(w1, 3);
    i32 idx0 = 0, idx1 = 1;
    CHECK(SAPutElement(sa, &idx0, &b0) == kS_OK, "SafeArrayPut BSTR 0");
    CHECK(SAPutElement(sa, &idx1, &b1) == kS_OK, "SafeArrayPut BSTR 1");
    // Put copies: freeing the caller's BSTR must not break the array.
    SysFreeString(b0);
    SysFreeString(b1);
    u16* got0 = nullptr;
    u16* got1 = nullptr;
    CHECK(SAGetElement(sa, &idx0, &got0) == kS_OK &&
              wide_eq_ascii(got0, "one"),
          "SafeArrayGet BSTR 0 deep");
    CHECK(SAGetElement(sa, &idx1, &got1) == kS_OK &&
              wide_eq_ascii(got1, "two"),
          "SafeArrayGet BSTR 1 deep");
    CHECK(got0 != nullptr && got1 != nullptr, "SafeArrayGet BSTR non-null");
    SysFreeString(got0);
    SysFreeString(got1);
    CHECK(SADestroy(sa) == kS_OK, "SafeArrayDestroy BSTR ok");
  }

  // --- SafeArray: Copy / CopyData / Redim / DestroyData --------------------
  {
    u16* sa = SACreateVector(3, 0, 3);
    for (i32 i = 0; i < 3; ++i) {
      i32 val = i + 1;
      SAPutElement(sa, &i, &val);
    }
    u16* copy = nullptr;
    CHECK(SACopy(sa, &copy) == kS_OK && copy != nullptr,
          "SafeArrayCopy ok");
    CHECK(copy != sa, "SafeArrayCopy new descriptor");
    for (i32 i = 0; i < 3; ++i) {
      i32 got = 0;
      CHECK(SAGetElement(copy, &i, &got) == kS_OK && got == i + 1,
            "SafeArrayCopy values");
    }
    // Mutating the original must not touch the copy.
    i32 idx0 = 0, v99 = 99;
    SAPutElement(sa, &idx0, &v99);
    i32 got = 0;
    SAGetElement(copy, &idx0, &got);
    CHECK(got == 1, "SafeArrayCopy independent");
    // CopyData into a fresh array of the same shape.
    u16* dst = SACreateVector(3, 0, 3);
    CHECK(SACopyData(sa, dst) == kS_OK, "SafeArrayCopyData ok");
    SAGetElement(dst, &idx0, &got);
    CHECK(got == 99, "SafeArrayCopyData values");
    // Redim up then down.
    struct {
      u32 cElements;
      i32 lLbound;
    } b5 = {5, 0};
    CHECK(SARedim(sa, &b5) == kS_OK, "SafeArrayRedim up ok");
    i32 ub = -1;
    SAGetUBound(sa, 1, &ub);
    CHECK(ub == 4, "SafeArrayRedim up ubound 4");
    i32 idx4 = 4, got4 = -1;
    CHECK(SAGetElement(sa, &idx4, &got4) == kS_OK && got4 == 0,
          "SafeArrayRedim new elements zero");
    struct {
      u32 cElements;
      i32 lLbound;
    } b1 = {1, 0};
    CHECK(SARedim(sa, &b1) == kS_OK, "SafeArrayRedim down ok");
    SAGetUBound(sa, 1, &ub);
    CHECK(ub == 0, "SafeArrayRedim down ubound 0");
    // DestroyData keeps the descriptor, empties the data.
    CHECK(SADestroyData(dst) == kS_OK, "SafeArrayDestroyData ok");
    SAGetUBound(dst, 1, &ub);
    // R13: bounds survive DestroyData (Wine keeps rgsabound so a later
    // SafeArrayAllocData reallocates the same shape); pvData is nulled.
    CHECK(ub == 2 && *(void**)((u8*)dst + 16) == nullptr,
          "SafeArrayDestroyData empties data, keeps bounds");
    CHECK(SADestroy(sa) == kS_OK && SADestroy(copy) == kS_OK &&
              SADestroy(dst) == kS_OK,
          "SafeArrayDestroy trio ok");
  }

  // --- CoTaskMemSize (M-51) -------------------------------------------------
  {
    CHECK(CoTaskMemAlloc(0) == nullptr, "CoTaskMemAlloc 0 null");
    void* p = CoTaskMemAlloc(13);
    CHECK(p != nullptr, "CoTaskMemAlloc 13 ok");
    CHECK(CoTaskMemSize(p) == 13, "CoTaskMemSize answers 13 (not 0)");
    void* q = CoTaskMemRealloc(p, 40);
    CHECK(q != nullptr && CoTaskMemSize(q) == 40,
          "CoTaskMemRealloc keeps size 40");
    CoTaskMemFree(q);
    CHECK(CoTaskMemSize(nullptr) == 0, "CoTaskMemSize null 0");
  }

  // --- CoInitializeEx apartment rules (M-53) --------------------------------
  {
    // 0x2 = COINIT_APARTMENTTHREADED (STA), 0 = MTA.
    CHECK(CoInitializeEx(nullptr, 2) == kS_OK, "CoInitializeEx STA ok");
    // Real COM: same-model re-init on a thread returns S_FALSE.
    CHECK(CoInitializeEx(nullptr, 2) == kS_FALSE,
          "CoInitializeEx STA again S_FALSE");
    CHECK(CoInitializeEx(nullptr, 0) == kRpcEChangedMode,
          "CoInitializeEx STA->MTA is RPC_E_CHANGED_MODE");
    CoUninitialize();
    CoUninitialize();
    CHECK(CoInitializeEx(nullptr, 0) == kS_OK,
          "CoInitializeEx MTA ok after uninit");
    CHECK(CoInitializeEx(nullptr, 2) == kRpcEChangedMode,
          "CoInitializeEx MTA->STA is RPC_E_CHANGED_MODE");
    CoUninitialize();
    CHECK(CoInitialize(nullptr) == kS_OK, "CoInitialize (combase) ok");
    CoUninitialize();
  }

  // --- CoGetClassObject returns a real factory (M-52) -----------------------
  {
    const u8 unknown_clsid[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                  0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee,
                                  0xff, 0x00};
    void* out = (void*)0x1234;
    CHECK(CoGetClassObject(unknown_clsid, 1, nullptr, kIidIClassFactory,
                           &out) == kRegdbEClassNotReg,
          "CoGetClassObject unknown CLSID REGDB_E_CLASSNOTREG");
    CHECK(out == nullptr, "CoGetClassObject unknown out null");
    trt_ole_register_class(kTestClsid, test_factory, nullptr);
    void* factory = nullptr;
    CHECK(CoGetClassObject(kTestClsid, 1, nullptr, kIidIClassFactory,
                           &factory) == kS_OK,
          "CoGetClassObject known CLSID ok");
    CHECK(factory != nullptr, "CoGetClassObject factory non-null");
    // The factory is an IClassFactory: QI for IUnknown, then CreateInstance.
    using QIFn = i32 (TRT_GUEST_ABI*)(void*, const void*, void**);
    using CreateFn = i32 (TRT_GUEST_ABI*)(void*, void*, const void*, void**);
    using ReleaseFn = u32 (TRT_GUEST_ABI*)(void*);
    void** vtbl = *(void***)factory;
    auto qi = (QIFn)vtbl[0];
    auto create = (CreateFn)vtbl[3];
    auto release = (ReleaseFn)vtbl[2];
    void* unk = nullptr;
    CHECK(qi(factory, kIidIUnknown, &unk) == kS_OK && unk == factory,
          "factory QI IUnknown ok");
    release(factory);  // drop the QI ref
    void* obj = nullptr;
    CHECK(create(factory, nullptr, kIidIUnknown, &obj) == kS_OK &&
              obj == &g_test_obj,
          "factory CreateInstance returns personality object");
    CHECK(create(factory, (void*)0x1, kIidIUnknown, &obj) ==
              (i32)0x80040110,
          "factory CreateInstance rejects aggregation");
    CHECK(release(factory) == 0, "factory Release frees it");
  }

  // --- CoCreateGuid: real v4 UUIDs ------------------------------------------
  {
    u8 g1[16] = {};
    u8 g2[16] = {};
    CHECK(CoCreateGuid(g1) == kS_OK, "CoCreateGuid ok");
    CHECK(CoCreateGuid(g2) == kS_OK, "CoCreateGuid ok 2");
    CHECK((g1[7] & 0xF0) == 0x40, "CoCreateGuid version 4");
    CHECK((g1[8] & 0xC0) == 0x80, "CoCreateGuid variant 10xx");
    CHECK(memcmp(g1, g2, 16) != 0, "CoCreateGuid unique per call");
    CHECK(memcmp(g1, "TIRA", 4) != 0, "CoCreateGuid not the TIRA stub");
    CHECK(CoCreateGuid(nullptr) == kEInvalidArg, "CoCreateGuid null invalid");
  }

  // --- PropVariant: Init, BSTR/LPSTR deep copy, vectors ---------------------
  {
    u8 pv[24];
    memset(pv, 0xFF, sizeof(pv));
    PVInit(pv);
    bool all_zero = true;
    for (int i = 0; i < 24; ++i)
      if (pv[i]) all_zero = false;
    CHECK(all_zero, "PropVariantInit zeroes 24 bytes (old: 8)");
  }
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    u16 w[6];
    wide_from_ascii("hello", w, 6);
    u16* b = SysAllocStringLen(w, 5);
    *(u16*)src = kVtBstr;
    *(void**)(src + 8) = b;
    CHECK(PVCopy(dst, src) == kS_OK, "PropVariantCopy BSTR ok");
    CHECK(data_of(dst) != data_of(src), "PropVariantCopy BSTR new alloc");
    CHECK(wide_eq_ascii((u16*)data_of(dst), "hello"),
          "PropVariantCopy BSTR content");
    CHECK(PVClear(src) == kS_OK, "PropVariantClear src ok");
    CHECK(wide_eq_ascii((u16*)data_of(dst), "hello"),
          "PropVariantCopy BSTR survives source clear");
    CHECK(PVClear(dst) == kS_OK && vt_of(dst) == 0,
          "PropVariantClear dst empties");
  }
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    char* s = (char*)CoTaskMemAlloc(6);
    memcpy(s, "hello", 6);
    *(u16*)src = 30;  // VT_LPSTR
    *(void**)(src + 8) = s;
    CHECK(PVCopy(dst, src) == kS_OK, "PropVariantCopy LPSTR ok");
    CHECK(data_of(dst) != data_of(src), "PropVariantCopy LPSTR new alloc");
    CHECK(strcmp((const char*)data_of(dst), "hello") == 0,
          "PropVariantCopy LPSTR content");
    CHECK(PVClear(src) == kS_OK, "PropVariantClear LPSTR src ok");
    CHECK(strcmp((const char*)data_of(dst), "hello") == 0,
          "PropVariantCopy LPSTR survives source clear");
    CHECK(PVClear(dst) == kS_OK, "PropVariantClear LPSTR dst ok");
  }
  {
    // Vector of BSTRs: VT_VECTOR|VT_BSTR, cElems @8, pElems @16.
    u8 src[24] = {};
    u8 dst[24] = {};
    u16 w0[4], w1[4];
    wide_from_ascii("aa", w0, 4);
    wide_from_ascii("bb", w1, 4);
    u16** arr = (u16**)CoTaskMemAlloc(2 * sizeof(void*));
    arr[0] = SysAllocStringLen(w0, 2);
    arr[1] = SysAllocStringLen(w1, 2);
    *(u16*)src = (u16)(kVtVector | kVtBstr);
    *(u32*)(src + 8) = 2;
    *(void**)(src + 16) = arr;
    CHECK(PVCopy(dst, src) == kS_OK, "PropVariantCopy BSTR vector ok");
    CHECK(*(u32*)(dst + 8) == 2, "PropVariantCopy vector count");
    u16** darr = *(u16***)(dst + 16);
    CHECK(darr != nullptr && darr != arr, "PropVariantCopy vector new array");
    CHECK(darr && wide_eq_ascii(darr[0], "aa") &&
              wide_eq_ascii(darr[1], "bb"),
          "PropVariantCopy vector content");
    CHECK(darr && darr[0] != arr[0] && darr[1] != arr[1],
          "PropVariantCopy vector BSTRs are new allocs");
    CHECK(PVClear(src) == kS_OK, "PropVariantClear vector src ok");
    CHECK(darr && wide_eq_ascii(darr[0], "aa"),
          "PropVariantCopy vector survives source clear");
    CHECK(PVClear(dst) == kS_OK && vt_of(dst) == 0,
          "PropVariantClear vector dst ok");
  }

  // --- PropVariantTo* converters ---------------------------------------------
  {
    u8 pv[24] = {};
    u32 u32v = 0;
    i32 i32v = 0;
    double dv = 0;
    i32 bv = -1;
    u16 text[64];
    *(u16*)pv = kVtI4;
    *(i32*)(pv + 8) = 42;
    CHECK(PVToU32(pv, &u32v) == kS_OK && u32v == 42, "PVToUInt32 I4 42");
    CHECK(PVToI32(pv, &i32v) == kS_OK && i32v == 42, "PVToInt32 I4 42");
    CHECK(PVToDouble(pv, &dv) == kS_OK && dv == 42.0, "PVToDouble I4 42");
    CHECK(PVToBool(pv, &bv) == kS_OK && bv == 1, "PVToBoolean I4 42 true");
    CHECK(PVToString(pv, text, 64) == kS_OK && wide_eq_ascii(text, "42"),
          "PVToString I4 42");
    u16* bstr = nullptr;
    CHECK(PVToBSTR(pv, &bstr) == kS_OK && bstr != nullptr &&
              SysStringLen(bstr) == 2 && wide_eq_ascii(bstr, "42"),
          "PVToBSTR I4 42");
    SysFreeString(bstr);
    *(i32*)(pv + 8) = -5;
    CHECK(PVToU32(pv, &u32v) == kDispETypeMismatch,
          "PVToUInt32 rejects negative I4");
    CHECK(PVToI32(pv, &i32v) == kS_OK && i32v == -5,
          "PVToInt32 I4 -5");
    // BSTR source: parsed as a number / boolean / text.
    u8 pvb[24] = {};
    u16 w[8];
    wide_from_ascii("123", w, 8);
    u16* nb = SysAllocStringLen(w, 3);
    *(u16*)pvb = kVtBstr;
    *(void**)(pvb + 8) = nb;
    CHECK(PVToU32(pvb, &u32v) == kS_OK && u32v == 123,
          "PVToUInt32 BSTR 123");
    CHECK(PVToDouble(pvb, &dv) == kS_OK && dv == 123.0,
          "PVToDouble BSTR 123");
    CHECK(PVToString(pvb, text, 64) == kS_OK &&
              wide_eq_ascii(text, "123"),
          "PVToString BSTR 123");
    CHECK(PVClear(pvb) == kS_OK, "PVTo* BSTR cleanup");
    u8 pvt[24] = {};
    wide_from_ascii("true", w, 8);
    u16* tb = SysAllocStringLen(w, 4);
    *(u16*)pvt = kVtBstr;
    *(void**)(pvt + 8) = tb;
    CHECK(PVToBool(pvt, &bv) == kS_OK && bv == 1,
          "PVToBoolean BSTR true");
    CHECK(PVClear(pvt) == kS_OK, "PVToBoolean BSTR cleanup");
    // VT_BOOL source.
    u8 pvbool[24] = {};
    *(u16*)pvbool = kVtBool;
    *(i16*)(pvbool + 8) = -1;
    CHECK(PVToBool(pvbool, &bv) == kS_OK && bv == 1,
          "PVToBoolean VT_BOOL -1 true");
    CHECK(PVToString(pvbool, text, 64) == kS_OK &&
              wide_eq_ascii(text, "true"),
          "PVToString VT_BOOL true");
  }

  // --- rpcrt4: UUID family ---------------------------------------------------
  {
    using UuidCreateFn = i32 (TRT_STDCALL*)(void*);
    using UuidCreateSeqFn = i32 (TRT_STDCALL*)(void*);
    using UuidToStringWFn = i32 (TRT_STDCALL*)(const void*, u16**);
    using UuidToStringAFn = i32 (TRT_STDCALL*)(const void*, u8**);
    using UuidFromStringWFn = i32 (TRT_STDCALL*)(const u16*, void*);
    using UuidFromStringAFn = i32 (TRT_STDCALL*)(const u8*, void*);
    using UuidEqualFn = i32 (TRT_STDCALL*)(const void*, const void*, i32*);
    using UuidIsNilFn = i32 (TRT_STDCALL*)(const void*, i32*);
    using UuidHashFn = u16 (TRT_STDCALL*)(const void*, i32*);
    using UuidCompareFn = i32 (TRT_STDCALL*)(const void*, const void*, i32*);
    using RpcStringFreeWFn = i32 (TRT_STDCALL*)(u16**);
    using RpcStringFreeAFn = i32 (TRT_STDCALL*)(u8**);
    using NdrServerCallFn = i32 (TRT_STDCALL*)(void*);
    auto UuidCreate = resolve<UuidCreateFn>("rpcrt4.dll", "UuidCreate");
    auto UuidCreateSequential =
        resolve<UuidCreateSeqFn>("rpcrt4.dll", "UuidCreateSequential");
    auto UuidToStringW =
        resolve<UuidToStringWFn>("rpcrt4.dll", "UuidToStringW");
    auto UuidToStringA =
        resolve<UuidToStringAFn>("rpcrt4.dll", "UuidToStringA");
    auto UuidFromStringW =
        resolve<UuidFromStringWFn>("rpcrt4.dll", "UuidFromStringW");
    auto UuidFromStringA =
        resolve<UuidFromStringAFn>("rpcrt4.dll", "UuidFromStringA");
    auto UuidEqual = resolve<UuidEqualFn>("rpcrt4.dll", "UuidEqual");
    auto UuidIsNil = resolve<UuidIsNilFn>("rpcrt4.dll", "UuidIsNil");
    auto UuidHash = resolve<UuidHashFn>("rpcrt4.dll", "UuidHash");
    auto UuidCompare = resolve<UuidCompareFn>("rpcrt4.dll", "UuidCompare");
    auto RpcStringFreeW =
        resolve<RpcStringFreeWFn>("rpcrt4.dll", "RpcStringFreeW");
    auto RpcStringFreeA =
        resolve<RpcStringFreeAFn>("rpcrt4.dll", "RpcStringFreeA");
    auto NdrServerCall = resolve<NdrServerCallFn>("rpcrt4.dll", "NdrServerCall");
    CHECK(UuidCreate && UuidCreateSequential && UuidToStringW &&
              UuidToStringA && UuidFromStringW && UuidFromStringA &&
              UuidEqual && UuidIsNil && UuidHash && UuidCompare &&
              RpcStringFreeW && RpcStringFreeA && NdrServerCall,
          "resolve rpcrt4 fns");

    u8 g1[16] = {};
    u8 g2[16] = {};
    CHECK(UuidCreate(g1) == 0, "UuidCreate ok");
    CHECK(UuidCreate(g2) == 0, "UuidCreate ok 2");
    CHECK((g1[7] & 0xF0) == 0x40, "UuidCreate version 4 (byte 7)");
    CHECK((g1[8] & 0xC0) == 0x80, "UuidCreate variant 10xx");
    CHECK(memcmp(g1, g2, 16) != 0, "UuidCreate unique");
    u8 s1[16] = {};
    u8 s2[16] = {};
    CHECK(UuidCreateSequential(s1) == 0, "UuidCreateSequential ok");
    CHECK(UuidCreateSequential(s2) == 0, "UuidCreateSequential ok 2");
    CHECK((s1[7] & 0xF0) == 0x10, "UuidCreateSequential version 1");
    CHECK(memcmp(s1, s2, 16) != 0, "UuidCreateSequential unique");
    // ToStringW round-trips through FromStringW (struct order).
    u16* wstr = nullptr;
    CHECK(UuidToStringW(g1, &wstr) == 0 && wstr != nullptr,
          "UuidToStringW ok");
    // UuidToStringW returns a plain RPC wide string, not a BSTR.
    size_t uuid_wlen = 0;
    if (wstr) while (wstr[uuid_wlen]) ++uuid_wlen;
    CHECK(uuid_wlen == 36, "UuidToStringW len 36");
    CHECK(wstr[8] == '-' && wstr[13] == '-' && wstr[18] == '-' &&
              wstr[23] == '-',
          "UuidToStringW dash positions");
    CHECK(wstr[14] == '4', "UuidToStringW version digit 4");
    u8 parsed[16] = {};
    CHECK(UuidFromStringW(wstr, parsed) == 0, "UuidFromStringW ok");
    i32 st = -1;
    CHECK(UuidEqual(g1, parsed, &st) == 1 && st == 0,
          "UuidFromStringW round-trips");
    CHECK(RpcStringFreeW(&wstr) == 0 && wstr == nullptr,
          "RpcStringFreeW frees + nulls");
    // ToStringA / FromStringA.
    u8* astr = nullptr;
    CHECK(UuidToStringA(g1, &astr) == 0 && astr != nullptr,
          "UuidToStringA ok");
    CHECK(strlen((const char*)astr) == 36, "UuidToStringA len 36");
    u8 parsed2[16] = {};
    CHECK(UuidFromStringA(astr, parsed2) == 0, "UuidFromStringA ok");
    CHECK(UuidEqual(g1, parsed2, &st) == 1, "UuidFromStringA round-trips");
    CHECK(RpcStringFreeA(&astr) == 0 && astr == nullptr,
          "RpcStringFreeA frees + nulls");
    CHECK(UuidFromStringA((const u8*)"garbage", parsed2) == 1705,
          "UuidFromStringA rejects garbage (1705)");
    CHECK(UuidFromStringW(nullptr, parsed2) == 1705,
          "UuidFromStringW null rejects (1705)");
    // Equal / IsNil / Hash / Compare.
    CHECK(UuidEqual(g1, g1, &st) == 1, "UuidEqual self 1");
    CHECK(UuidEqual(g1, g2, &st) == 0, "UuidEqual different 0");
    u8 nil[16] = {};
    CHECK(UuidIsNil(nil, &st) == 1, "UuidIsNil zero 1");
    CHECK(UuidIsNil(g1, &st) == 0, "UuidIsNil nonzero 0");
    CHECK(UuidHash(g1, &st) == UuidHash(g1, &st), "UuidHash deterministic");
    CHECK(UuidCompare(g1, g1, &st) == 0, "UuidCompare self 0");
    int cmp = UuidCompare(g1, g2, &st);
    CHECK(cmp == -UuidCompare(g2, g1, &st) && (cmp == -1 || cmp == 1),
          "UuidCompare antisymmetric");
    CHECK(NdrServerCall(nullptr) == 1722,
          "NdrServerCall honest RPC_S_SERVER_UNAVAILABLE");
  }

  // --- rpcrt4 R8: string bindings, binding handles, honest RPC fail --------
  {
    using ComposeAFn = i32 (TRT_STDCALL*)(const void*, const char*,
                                          const char*, const char*,
                                          const char*, char**);
    using ComposeWFn = i32 (TRT_STDCALL*)(const void*, const u16*,
                                          const u16*, const u16*,
                                          const u16*, u16**);
    using ParseAFn = i32 (TRT_STDCALL*)(const char*, void**, char**, char**,
                                        char**, char**);
    using ParseWFn = i32 (TRT_STDCALL*)(const u16*, void**, u16**, u16**,
                                        u16**, u16**);
    using FromStrAFn = i32 (TRT_STDCALL*)(const char*, void**);
    using FromStrWFn = i32 (TRT_STDCALL*)(const u16*, void**);
    using ToStrAFn = i32 (TRT_STDCALL*)(void*, char**);
    using BindFreeFn = i32 (TRT_STDCALL*)(void**);
    using BindCopyFn = i32 (TRT_STDCALL*)(void*, void**);
    using BindResetFn = i32 (TRT_STDCALL*)(void*);
    using InqObjFn = i32 (TRT_STDCALL*)(void*, void*);
    using SetObjFn = i32 (TRT_STDCALL*)(void*, const void*);
    using SetAuthAFn = i32 (TRT_STDCALL*)(void*, const char*, u32, u32,
                                          void*, u32);
    using InqAuthAFn = i32 (TRT_STDCALL*)(void*, char**, u32*, u32*, void**,
                                          u32*);
    using EpResolveFn = i32 (TRT_STDCALL*)(void*, void*);
    using IsProtseqAFn = i32 (TRT_STDCALL*)(const char*);
    using InqProtseqsFn = i32 (TRT_STDCALL*)(void**);
    using VecFreeFn = i32 (TRT_STDCALL*)(void**);
    using UuidNilFn = i32 (TRT_STDCALL*)(void*);
    using StrFreeAFn = i32 (TRT_STDCALL*)(char**);
    using StrFreeWFn = i32 (TRT_STDCALL*)(u16**);
    using NdrClientFn = void* (TRT_GUEST_ABI*)(void*, u8*, ...);
    using NdrServerFn = i32 (TRT_STDCALL*)(void*);
    using MidlAllocFn = void* (TRT_GUEST_ABI*)(u64);
    using MidlFreeFn = void (TRT_GUEST_ABI*)(void*);
    auto ComposeA = resolve<ComposeAFn>("rpcrt4.dll",
                                        "RpcStringBindingComposeA");
    auto ComposeW = resolve<ComposeWFn>("rpcrt4.dll",
                                        "RpcStringBindingComposeW");
    auto ParseA = resolve<ParseAFn>("rpcrt4.dll", "RpcStringBindingParseA");
    auto ParseW = resolve<ParseWFn>("rpcrt4.dll", "RpcStringBindingParseW");
    auto FromStrA = resolve<FromStrAFn>("rpcrt4.dll",
                                        "RpcBindingFromStringBindingA");
    auto FromStrW = resolve<FromStrWFn>("rpcrt4.dll",
                                        "RpcBindingFromStringBindingW");
    auto ToStrA = resolve<ToStrAFn>("rpcrt4.dll",
                                    "RpcBindingToStringBindingA");
    auto BindFree = resolve<BindFreeFn>("rpcrt4.dll", "RpcBindingFree");
    auto BindCopy = resolve<BindCopyFn>("rpcrt4.dll", "RpcBindingCopy");
    auto BindReset = resolve<BindResetFn>("rpcrt4.dll", "RpcBindingReset");
    auto InqObj = resolve<InqObjFn>("rpcrt4.dll", "RpcBindingInqObject");
    auto SetObj = resolve<SetObjFn>("rpcrt4.dll", "RpcBindingSetObject");
    auto SetAuthA = resolve<SetAuthAFn>("rpcrt4.dll",
                                        "RpcBindingSetAuthInfoA");
    auto InqAuthA = resolve<InqAuthAFn>("rpcrt4.dll",
                                        "RpcBindingInqAuthInfoA");
    auto EpResolve = resolve<EpResolveFn>("rpcrt4.dll",
                                          "RpcEpResolveBinding");
    auto IsProtseqA = resolve<IsProtseqAFn>("rpcrt4.dll",
                                            "RpcNetworkIsProtseqValidA");
    auto InqProtseqsA = resolve<InqProtseqsFn>("rpcrt4.dll",
                                               "RpcNetworkInqProtseqsA");
    auto ProtseqVecFreeA = resolve<VecFreeFn>("rpcrt4.dll",
                                              "RpcProtseqVectorFreeA");
    auto UuidCreateNil = resolve<UuidNilFn>("rpcrt4.dll", "UuidCreateNil");
    auto RpcStringFreeA2 = resolve<StrFreeAFn>("rpcrt4.dll",
                                               "RpcStringFreeA");
    auto RpcStringFreeW2 = resolve<StrFreeWFn>("rpcrt4.dll",
                                               "RpcStringFreeW");
    auto NdrClientCall2 = resolve<NdrClientFn>("rpcrt4.dll",
                                               "NdrClientCall2");
    auto NdrServerCall2 = resolve<NdrServerFn>("rpcrt4.dll",
                                               "NdrServerCall2");
    auto NdrAsyncServerCall = resolve<NdrServerFn>("rpcrt4.dll",
                                                   "NdrAsyncServerCall");
    auto MidlAlloc = resolve<MidlAllocFn>("rpcrt4.dll",
                                          "MIDL_user_allocate");
    auto MidlFree = resolve<MidlFreeFn>("rpcrt4.dll", "MIDL_user_free");
    CHECK(ComposeA && ComposeW && ParseA && ParseW && FromStrA && FromStrW &&
              ToStrA && BindFree && BindCopy && BindReset && InqObj &&
              SetObj && SetAuthA && InqAuthA && EpResolve && IsProtseqA &&
              InqProtseqsA && ProtseqVecFreeA && UuidCreateNil &&
              NdrClientCall2 && NdrServerCall2 && NdrAsyncServerCall &&
              MidlAlloc && MidlFree,
          "resolve rpcrt4 R8 fns");

    // UuidCreateNil + StringToUuid alias round-trip.
    u8 nilu[16];
    memset(nilu, 0xFF, 16);
    CHECK(UuidCreateNil(nilu) == 0 && nilu[0] == 0 && nilu[15] == 0,
          "UuidCreateNil zeros");
    CHECK(UuidCreateNil(nullptr) == 87, "UuidCreateNil null 87");
    using FromStrUuidFn = i32 (TRT_STDCALL*)(const u8*, void*);
    auto StringToUuidA = resolve<FromStrUuidFn>("rpcrt4.dll",
                                                "StringToUuidA");
    u8 stu[16] = {};
    CHECK(StringToUuidA &&
              StringToUuidA((const u8*)"12345678-1234-1234-1234-"
                                       "123456789abc", stu) == 0 &&
              stu[3] == 0x12 && stu[0] == 0x78,
          "StringToUuidA parses struct order");

    // Compose A: full, minimal, nil-uuid, errors.
    u8 obj[16] = {};
    CHECK(StringToUuidA((const u8*)"12345678-1234-1234-1234-123456789abc",
                        obj) == 0,
          "obj uuid parse");
    char* composed = nullptr;
    CHECK(ComposeA(obj, "ncacn_ip_tcp", "192.168.1.5", "135", "opt=1",
                   &composed) == 0 &&
              composed &&
              strcmp(composed, "12345678-1234-1234-1234-123456789abc@"
                               "ncacn_ip_tcp:192.168.1.5[135,opt=1]") == 0,
          "ComposeA full exact");
    // Parse(Compose(x)) == x components.
    void* puuid = nullptr;
    char *pproto = nullptr, *paddr = nullptr, *pend = nullptr,
         *popts = nullptr;
    CHECK(ParseA(composed, &puuid, &pproto, &paddr, &pend, &popts) == 0 &&
              puuid && memcmp(puuid, obj, 16) == 0 &&
              strcmp(pproto, "ncacn_ip_tcp") == 0 &&
              strcmp(paddr, "192.168.1.5") == 0 &&
              strcmp(pend, "135") == 0 && strcmp(popts, "opt=1") == 0,
          "ParseA(ComposeA) components");
    // Compose(Parse(s)) == s for canonical s.
    char* recomposed = nullptr;
    CHECK(ComposeA(puuid, pproto, paddr, pend, popts, &recomposed) == 0 &&
              recomposed && strcmp(recomposed, composed) == 0,
          "ComposeA(ParseA(s)) == s");
    RpcStringFreeA2(&recomposed);
    RpcStringFreeA2((char**)&puuid);
    RpcStringFreeA2(&pproto); RpcStringFreeA2(&paddr);
    RpcStringFreeA2(&pend); RpcStringFreeA2(&popts);
    RpcStringFreeA2(&composed);
    char* minimal = nullptr;
    CHECK(ComposeA(nilu, "ncalrpc", nullptr, nullptr, nullptr,
                   &minimal) == 0 &&
              minimal && strcmp(minimal, "ncalrpc:") == 0,
          "ComposeA minimal, nil uuid omits prefix");
    RpcStringFreeA2(&minimal);
    char* bad = (char*)1;
    CHECK(ComposeA(nullptr, nullptr, nullptr, nullptr, nullptr, &bad) ==
                  1700 &&
              bad == nullptr,
          "ComposeA null protseq 1700");
    CHECK(ComposeA(nullptr, "ncalrpc", nullptr, nullptr, nullptr,
                   nullptr) == 87,
          "ComposeA null out 87");
    // Compose W matches A content.
    u16 wproto[16], waddr[16], wend[16];
    wide_from_ascii("ncalrpc", wproto, 16);
    wide_from_ascii("", waddr, 16);
    wide_from_ascii("MyPipe", wend, 16);
    u16* wcomposed = nullptr;
    CHECK(ComposeW(nullptr, wproto, waddr, wend, nullptr, &wcomposed) ==
                  0 &&
              wcomposed && wide_eq_ascii(wcomposed, "ncalrpc:[MyPipe]"),
          "ComposeW exact");
    // Parse W spot-check.
    void* wuuid = nullptr;
    u16 *wp = nullptr, *wa = nullptr, *we = nullptr, *wo = nullptr;
    CHECK(ParseW(wcomposed, &wuuid, &wp, &wa, &we, &wo) == 0 && wp &&
              wide_eq_ascii(wp, "ncalrpc") && we &&
              wide_eq_ascii(we, "MyPipe") && wo && wo[0] == 0,
          "ParseW components");
    RpcStringFreeW2(&wp); RpcStringFreeW2(&wa);
    RpcStringFreeW2(&we); RpcStringFreeW2(&wo);
    RpcStringFreeA2((char**)&wuuid);
    RpcStringFreeW2(&wcomposed);
    // Parse errors null the outs.
    char *ep = (char*)1, *ea = (char*)1, *ee = (char*)1, *eo = (char*)1;
    void* eu = (void*)1;
    CHECK(ParseA("nocolon", &eu, &ep, &ea, &ee, &eo) == 1700 && !eu &&
              !ep && !ea && !ee && !eo,
          "ParseA no colon 1700 + nulls outs");
    CHECK(ParseA("zzzz@ncacn_ip_tcp:host[135]", &eu, &ep, &ea, &ee,
                 &eo) == 1705,
          "ParseA bad uuid prefix 1705");
    CHECK(ParseA("ncacn_ip_tcp:host[135", &eu, &ep, &ea, &ee, &eo) ==
              1706,
          "ParseA unterminated bracket 1706");
    CHECK(ParseA(nullptr, &eu, &ep, &ea, &ee, &eo) == 1700,
          "ParseA null 1700");
    // No brackets -> empty endpoint/options; no uuid -> nil uuid.
    CHECK(ParseA("ncacn_ip_tcp:host", &eu, &ep, &ea, &ee, &eo) == 0 &&
              eu && ((u8*)eu)[0] == 0 && ee && ee[0] == 0 && eo &&
              eo[0] == 0,
          "ParseA no brackets empty endpoint/options, nil uuid");
    RpcStringFreeA2((char**)&eu);
    RpcStringFreeA2(&ep); RpcStringFreeA2(&ea);
    RpcStringFreeA2(&ee); RpcStringFreeA2(&eo);

    // Binding handle lifecycle.
    void* binding = nullptr;
    CHECK(FromStrA("ncacn_ip_tcp:192.168.1.5[135]", &binding) == 0 &&
              binding != nullptr,
          "FromStringBinding tcp handle");
    char* roundtrip = nullptr;
    CHECK(ToStrA(binding, &roundtrip) == 0 && roundtrip &&
              strcmp(roundtrip, "ncacn_ip_tcp:192.168.1.5[135]") == 0,
          "ToStringBinding round-trips");
    RpcStringFreeA2(&roundtrip);
    u8 inq[16];
    memset(inq, 0xFF, 16);
    CHECK(InqObj(binding, inq) == 0 && inq[0] == 0 && inq[15] == 0,
          "InqObject nil initially");
    CHECK(SetObj(binding, obj) == 0 && InqObj(binding, inq) == 0 &&
              memcmp(inq, obj, 16) == 0,
          "SetObject/InqObject reflected");
    CHECK(ToStrA(binding, &roundtrip) == 0 && roundtrip &&
              strstr(roundtrip, "@ncacn_ip_tcp:") != nullptr,
          "SetObject reflected in ToStringBinding");
    RpcStringFreeA2(&roundtrip);
    void* copy = nullptr;
    CHECK(BindCopy(binding, &copy) == 0 && copy && copy != binding,
          "BindingCopy");
    CHECK(BindReset(binding) == 0, "BindingReset valid 0");
    CHECK(BindFree(&binding) == 0 && binding == nullptr,
          "BindingFree nulls");
    CHECK(BindFree(&binding) == 0, "BindingFree null handle 0");
    CHECK(BindFree(nullptr) == 87, "BindingFree null ptr 87");
    CHECK(ToStrA(copy, &roundtrip) == 0 && roundtrip &&
              strstr(roundtrip, "192.168.1.5") != nullptr,
          "copy independent after original freed");
    RpcStringFreeA2(&roundtrip);
    // Auth + endpoint resolution honesty.
    CHECK(SetAuthA(copy, "host", 5, 10, nullptr, 0) == 1764,
          "SetAuthInfo 1764 cannot support");
    char* princ = (char*)1;
    u32 lvl = 9, svc = 9, authz = 9;
    void* ident = (void*)1;
    CHECK(InqAuthA(copy, &princ, &lvl, &svc, &ident, &authz) == 1746 &&
              !princ && lvl == 0 && !ident,
          "InqAuthInfo 1746 no auth");
    CHECK(EpResolve(copy, nullptr) == 1722,
          "EpResolveBinding 1722 server unavailable");
    BindFree(&copy);
    // Bad handle / unknown protseq / malformed.
    u8 garbage[64] = {};
    char* gs = nullptr;
    CHECK(ToStrA(garbage, &gs) == 1702 && gs == nullptr,
          "ToStringBinding bad handle 1702");
    CHECK(BindReset(garbage) == 1702, "BindingReset bad handle 1702");
    CHECK(EpResolve(garbage, nullptr) == 1702,
          "EpResolve bad handle 1702");
    void* nb = (void*)1;
    CHECK(FromStrA("bogus_proto:host[1]", &nb) == 1703 && nb == nullptr,
          "FromStringBinding unknown protseq 1703");
    CHECK(FromStrA("garbage", &nb) == 1700 && nb == nullptr,
          "FromStringBinding malformed propagates 1700");
    u16 wbind[32];
    wide_from_ascii("ncalrpc:[Pipe]", wbind, 32);
    void* wb = nullptr;
    CHECK(FromStrW(wbind, &wb) == 0 && wb != nullptr,
          "FromStringBindingW ncalrpc");
    BindFree(&wb);

    // Protseq probing.
    CHECK(IsProtseqA("ncalrpc") == 0 && IsProtseqA("NCACN_IP_TCP") == 0,
          "IsProtseqValid known (case-insensitive)");
    CHECK(IsProtseqA("bogus_proto") == 1744 && IsProtseqA(nullptr) == 1744,
          "IsProtseqValid unknown/null 1744");
    void* vec = nullptr;
    CHECK(InqProtseqsA(&vec) == 0 && vec != nullptr, "InqProtseqsA ok");
    if (vec) {
      u32 count = *(u32*)vec;
      CHECK(count > 0, "InqProtseqs count > 0");
      bool has_ncalrpc = false;
      for (u32 i = 0; i < count; ++i) {
        const char* s = ((char**)vec)[1 + i];
        if (s && strcmp(s, "ncalrpc") == 0) has_ncalrpc = true;
      }
      CHECK(has_ncalrpc, "InqProtseqs contains ncalrpc");
    }
    CHECK(ProtseqVecFreeA(&vec) == 0 && vec == nullptr,
          "ProtseqVectorFree nulls");
    CHECK(ProtseqVecFreeA(&vec) == 0, "ProtseqVectorFree null 0");

    // Server / mgmt honesty.
    using UseEpAFn = i32 (TRT_STDCALL*)(const char*, u32, const char*,
                                        void*);
    using RegisterIfFn = i32 (TRT_STDCALL*)(void*, void*, void*);
    using UnregisterIfFn = i32 (TRT_STDCALL*)(void*, void*, i32);
    using ListenFn = i32 (TRT_STDCALL*)(u32, u32, i32);
    using InqBindingsFn = i32 (TRT_STDCALL*)(void**);
    using MgmtFn = i32 (TRT_STDCALL*)(void*);
    using VoidRpcFn = i32 (TRT_STDCALL*)();
    auto UseEpA = resolve<UseEpAFn>("rpcrt4.dll", "RpcServerUseProtseqEpA");
    auto RegisterIf = resolve<RegisterIfFn>("rpcrt4.dll",
                                            "RpcServerRegisterIf");
    auto UnregisterIf = resolve<UnregisterIfFn>("rpcrt4.dll",
                                                "RpcServerUnregisterIf");
    auto Listen = resolve<ListenFn>("rpcrt4.dll", "RpcServerListen");
    auto InqBindings = resolve<InqBindingsFn>("rpcrt4.dll",
                                              "RpcServerInqBindings");
    auto IsListening = resolve<MgmtFn>("rpcrt4.dll",
                                      "RpcMgmtIsServerListening");
    auto StopListening = resolve<MgmtFn>("rpcrt4.dll",
                                        "RpcMgmtStopServerListening");
    auto WaitListen = resolve<VoidRpcFn>("rpcrt4.dll",
                                         "RpcMgmtWaitServerListen");
    auto TestCancel = resolve<VoidRpcFn>("rpcrt4.dll", "RpcTestCancel");
    auto RevertToSelf = resolve<VoidRpcFn>("rpcrt4.dll", "RpcRevertToSelf");
    auto Impersonate = resolve<MgmtFn>("rpcrt4.dll", "RpcImpersonateClient");
    auto BindVecFree = resolve<VecFreeFn>("rpcrt4.dll",
                                          "RpcBindingVectorFree");
    CHECK(UseEpA && RegisterIf && UnregisterIf && Listen && InqBindings &&
              IsListening && StopListening && WaitListen && TestCancel &&
              RevertToSelf && Impersonate && BindVecFree,
          "resolve rpcrt4 server/mgmt fns");
    CHECK(UseEpA("ncalrpc", 10, "Pipe", nullptr) == 1764,
          "RpcServerUseProtseqEp 1764");
    CHECK(RegisterIf(nullptr, nullptr, nullptr) == 1764,
          "RpcServerRegisterIf 1764");
    CHECK(Listen(1, 10, 0) == 1764, "RpcServerListen 1764");
    CHECK(UnregisterIf(nullptr, nullptr, 0) == 1717,
          "RpcServerUnregisterIf 1717 unknown if");
    void* bvec = (void*)1;
    CHECK(InqBindings(&bvec) == 1718 && bvec == nullptr,
          "RpcServerInqBindings 1718 + null out");
    CHECK(IsListening(nullptr) == 1715, "RpcMgmtIsServerListening 1715");
    CHECK(StopListening(nullptr) == 1715,
          "RpcMgmtStopServerListening 1715");
    CHECK(WaitListen() == 1715, "RpcMgmtWaitServerListen 1715 no hang");
    CHECK(TestCancel() == 1725, "RpcTestCancel 1725 no call active");
    CHECK(RevertToSelf() == 0, "RpcRevertToSelf truthful no-op 0");
    CHECK(Impersonate(nullptr) == 1764, "RpcImpersonateClient 1764");
    void* nullvec = nullptr;
    CHECK(BindVecFree(&nullvec) == 0 && BindVecFree(nullptr) == 87,
          "RpcBindingVectorFree null cases");
    CHECK(NdrServerCall2(nullptr) == 1722 &&
              NdrAsyncServerCall(nullptr) == 1722,
          "NdrServerCall2/AsyncServerCall 1722");

    // MIDL allocator pair over heap.
    void* midl = MidlAlloc(64);
    CHECK(midl != nullptr, "MIDL_user_allocate");
    if (midl) memset(midl, 0xAB, 64);
    MidlFree(midl);
    MidlFree(nullptr);
    CHECK(true, "MIDL_user_free incl null");

    // RpcRaiseException + NdrClientCall raise path via VEH.
    using RaiseFn = void (TRT_STDCALL*)(i32);
    auto RpcRaiseException = resolve<RaiseFn>("rpcrt4.dll",
                                              "RpcRaiseException");
    CHECK(RpcRaiseException != nullptr, "resolve RpcRaiseException");
    void* veh = trt_AddVectoredExceptionHandler(1, (void*)&rpc_test_veh);
    CHECK(veh != nullptr, "install rpc test VEH");
    g_rpc_caught_code = 0;
    RpcRaiseException(1764);
    CHECK(g_rpc_caught_code == 1764,
          "RpcRaiseException delivers status to VEH");
    g_rpc_caught_code = 0;
    void* ndr_ret = NdrClientCall2(nullptr, nullptr, 1, 2);
    CHECK(g_rpc_caught_code == 1722 && ndr_ret == nullptr,
          "NdrClientCall2 raises 1722, nullptr after catch");
    trt_RemoveVectoredExceptionHandler(veh);
  }


  // --- msvbvm60: __vbaLenBstr* ------------------------------------------------
  {
    using VbaLenFn = u32 (TRT_GUEST_ABI*)(const u16*);
    auto vbaLen = resolve<VbaLenFn>("msvbvm60.dll", "__vbaLenBstr");
    auto vbaLenB = resolve<VbaLenFn>("msvbvm60.dll", "__vbaLenBstrB");
    CHECK(vbaLen && vbaLenB, "resolve msvbvm60 fns");
    u16 w[6];
    wide_from_ascii("hello", w, 6);
    u16* b = SysAllocStringLen(w, 5);
    CHECK(vbaLen(b) == 5, "__vbaLenBstr 5 chars");
    CHECK(vbaLenB(b) == 10, "__vbaLenBstrB 10 bytes");
    CHECK(vbaLen(nullptr) == 0, "__vbaLenBstr null 0");
    CHECK(vbaLenB(nullptr) == 0, "__vbaLenBstrB null 0");
    SysFreeString(b);
  }

  // --- combase CoTaskMemSize mirrors ole32 -----------------------------------
  {
    using CoTaskMemSizeFn = u32 (TRT_GUEST_ABI*)(void*);
    auto SizeCB = resolve<CoTaskMemSizeFn>("combase.dll", "CoTaskMemSize");
    CHECK(SizeCB != nullptr, "resolve combase CoTaskMemSize");
    void* p = CoTaskMemAlloc(9);
    CHECK(SizeCB(p) == 9, "combase CoTaskMemSize 9");
    CoTaskMemFree(p);
  }

  // --- core-smalls Disp* helpers + typelib honesty (audit fix 15) ---------
  {
    using DispGetIdsFn = i32 (TRT_GUEST_ABI*)(void*, void*, u32, i32*);
    using DispInvokeFn = i32 (TRT_GUEST_ABI*)(void*, void*, i32, const void*,
                                              u32, u16, void*, void*, void*,
                                              u32*);
    using LoadTypeLibExFn = i32 (TRT_GUEST_ABI*)(const u16*, u32, void**);
    using LoadRegTypeLibFn =
        i32 (TRT_GUEST_ABI*)(const void*, u16, u16, u32, void**);
    using RegisterTypeLibFn =
        i32 (TRT_GUEST_ABI*)(void*, const u16*, const u16*);
    auto DispGetIDsOfNames =
        resolve<DispGetIdsFn>("oleaut32.dll", "DispGetIDsOfNames");
    auto DispInvoke = resolve<DispInvokeFn>("oleaut32.dll", "DispInvoke");
    auto LoadTypeLibEx =
        resolve<LoadTypeLibExFn>("oleaut32.dll", "LoadTypeLibEx");
    auto LoadRegTypeLib =
        resolve<LoadRegTypeLibFn>("oleaut32.dll", "LoadRegTypeLib");
    auto RegisterTypeLib =
        resolve<RegisterTypeLibFn>("oleaut32.dll", "RegisterTypeLib");
    CHECK(DispGetIDsOfNames && DispInvoke && LoadTypeLibEx && LoadRegTypeLib &&
              RegisterTypeLib,
          "resolve Disp*/LoadTypeLibEx/LoadRegTypeLib/RegisterTypeLib");

    // DispGetIDsOfNames forwards to ITypeInfo slot 10.
    u16 name_a[8], name_b[8];
    wide_from_ascii("Alpha", name_a, 8);
    wide_from_ascii("Beta", name_b, 8);
    const u16* names[2] = {name_a, name_b};
    i32 dispids[2] = {-1, -1};
    CHECK(DispGetIDsOfNames(&g_fake_ti, (void*)names, 2, dispids) == kS_OK &&
              dispids[0] == 7 && dispids[1] == 8 && g_ti_getids_calls == 1,
          "DispGetIDsOfNames forwards to ITypeInfo::GetIDsOfNames");
    CHECK(DispGetIDsOfNames(nullptr, (void*)names, 2, dispids) ==
                  kEInvalidArg &&
              DispGetIDsOfNames(&g_fake_ti, nullptr, 2, dispids) ==
                  kEInvalidArg &&
              g_ti_getids_calls == 1,
          "DispGetIDsOfNames null args -> E_INVALIDARG, no forward");

    // DispInvoke forwards to ITypeInfo slot 11 with instance/dispid/flags.
    static const u8 iid_null[16] = {};
    u8 disp_params[32] = {};
    u8 var_result[24] = {};
    u32 arg_err = 0;
    void* instance = (void*)(uintptr_t)0x1234;
    CHECK(DispInvoke(instance, &g_fake_ti, 7, iid_null, 0,
                     1 /*DISPATCH_METHOD*/, disp_params, var_result, nullptr,
                     &arg_err) == kS_FALSE &&
              g_ti_invoke_calls == 1 &&
              g_ti_invoke_instance == instance && g_ti_invoke_dispid == 7 &&
              g_ti_invoke_flags == 1 &&
              g_ti_invoke_params == (void*)disp_params,
          "DispInvoke forwards to ITypeInfo::Invoke");
    CHECK(DispInvoke(instance, &g_fake_ti, 7, kIidIUnknown, 0, 1,
                     disp_params, var_result, nullptr, &arg_err) ==
                  (i32)0x80020001u &&
              g_ti_invoke_calls == 1,
          "DispInvoke non-NULL riid -> DISP_E_UNKNOWNINTERFACE, no forward");
    CHECK(DispInvoke(instance, nullptr, 7, iid_null, 0, 1, disp_params,
                     var_result, nullptr, &arg_err) == kEInvalidArg &&
              DispInvoke(nullptr, &g_fake_ti, 7, iid_null, 0, 1, disp_params,
                         var_result, nullptr, &arg_err) == kEInvalidArg &&
              g_ti_invoke_calls == 1,
          "DispInvoke null this/ptinfo -> E_INVALIDARG, no forward");

    // Typelib load/register: honest named failures, out nulled.
    u16 tl_path[16];
    wide_from_ascii("game.tlb", tl_path, 16);
    void* tl = (void*)(uintptr_t)0xdead;
    CHECK(LoadTypeLibEx(tl_path, 0 /*REGKIND_DEFAULT*/, &tl) ==
                  (i32)0x80029C4Au &&
              tl == nullptr,
          "LoadTypeLibEx -> TYPE_E_CANTLOADLIBRARY (no parser)");
    tl = (void*)(uintptr_t)0xdead;
    CHECK(LoadTypeLibEx(tl_path, 9 /*bad REGKIND*/, &tl) == kEInvalidArg &&
              tl == nullptr &&
              LoadTypeLibEx(nullptr, 0, &tl) == kEInvalidArg,
          "LoadTypeLibEx bad regkind/path -> E_INVALIDARG");
    tl = (void*)(uintptr_t)0xdead;
    CHECK(LoadRegTypeLib(kTestClsid, 1, 0, 0, &tl) == (i32)0x8002801Du &&
              tl == nullptr,
          "LoadRegTypeLib -> TYPE_E_LIBNOTREGISTERED");
    CHECK(RegisterTypeLib(&g_fake_ti, tl_path, nullptr) ==
                  (i32)0x80004001u &&
              RegisterTypeLib(nullptr, tl_path, nullptr) == kEInvalidArg,
          "RegisterTypeLib -> E_NOTIMPL (no typelib registry)");
  }

  // --- core-smalls symbol case fallback (audit fix 13) ---------------------
  {
    void* exact = trt_resolve_export("oleaut32.dll", "VariantInit", 0);
    CHECK(exact && trt_resolve_export("oleaut32.dll", "variantinit", 0) ==
                       exact &&
              trt_resolve_export("oleaut32.dll", "VARIANTINIT", 0) == exact &&
              trt_resolve_export("OLEAUT32.DLL", "VariantInit", 0) == exact,
          "symbol case fallback binds wrong-case import to same fn");
    CHECK(trt_module_query("oleaut32.dll", "VariantInit") == 1 &&
              trt_module_query("oleaut32.dll", "variantinit") == 1 &&
              trt_module_query("oleaut32.dll", "VariantInitNope") == 0 &&
              trt_resolve_export("oleaut32.dll", "VariantInitNope", 0) ==
                  nullptr,
          "module query agrees: CI binds, unknown still misses");
    // Exact wins when two registered names differ only by case; the CI
    // fallback takes the first table entry (documented in module_table).
    static const trt_named_fn k_case_fns[] = {
        {"CaseProbe", (void*)&case_probe_upper},
        {"caseprobe", (void*)&case_probe_lower},
    };
    trt_module_register("coresmalls-test.dll", TRT_ROUTE_BUILTIN, k_case_fns,
                        2);
    CHECK(trt_resolve_export("coresmalls-test.dll", "CaseProbe", 0) ==
                  (void*)&case_probe_upper &&
              trt_resolve_export("coresmalls-test.dll", "caseprobe", 0) ==
                  (void*)&case_probe_lower &&
              trt_resolve_export("coresmalls-test.dll", "CASEPROBE", 0) ==
                  (void*)&case_probe_upper,
          "exact symbol wins over case-insensitive fallback");
  }

  // --- COM routing unification + marshaling (2026-12-22 lane) -------------
  {
    // Same entry point, every module name, ONE function pointer.
    const char* kComModules[] = {"ole32.dll", "combase.dll",
                                 "api-ms-win-core-com-l1-1-0.dll",
                                 "api-ms-win-core-marshal-l1-1-0.dll",
                                 "ext-ms-win-com-combase-l1-1-0.dll",
                                 "api-ms-win-com-l1-1-0.dll"};
    const char* kComSymbols[] = {"CoCreateInstance", "CoRegisterClassObject",
                                 "CoMarshalInterface", "CoCreateInstanceEx",
                                 "CoGetCurrentProcess", "CoIncrementMTAUsage",
                                 "CoMarshalInterThreadInterfaceInStream"};
    for (const char* sym : kComSymbols) {
      void* first = trt_resolve_export(kComModules[0], sym, 0);
      bool same = first != nullptr;
      for (const char* mod : kComModules)
        if (trt_resolve_export(mod, sym, 0) != first) same = false;
      char what[96];
      snprintf(what, sizeof(what), "routing unified: %s one impl", sym);
      CHECK(same, what);
    }
    CHECK(trt_module_route("combase.dll") == TRT_ROUTE_BUILTIN,
          "combase route BUILTIN-first (not SYSTEM split-brain)");

    using MarshalITFn = i32 (TRT_GUEST_ABI*)(const void*, void*, void**);
    using GetAndReleaseFn = i32 (TRT_GUEST_ABI*)(void*, const void*, void**);
    using MarshalFn = i32 (TRT_GUEST_ABI*)(void*, const void*, void*, u32,
                                           void*, u32);
    using UnmarshalFn = i32 (TRT_GUEST_ABI*)(void*, const void*, void**);
    using ReleaseDataFn = i32 (TRT_GUEST_ABI*)(void*);
    using SizeMaxFn = i32 (TRT_GUEST_ABI*)(u32*, const void*, void*, u32,
                                           void*, u32);
    using CreateStreamFn = i32 (TRT_GUEST_ABI*)(void*, i32, void**);
    using SeekFn = i32 (TRT_GUEST_ABI*)(void*, i64, u32, u64*);
    using WriteFn = i32 (TRT_GUEST_ABI*)(void*, const void*, u32, u32*);
    auto MarshalIT = resolve<MarshalITFn>(
        "ole32.dll", "CoMarshalInterThreadInterfaceInStream");
    auto GetAndRelease = resolve<GetAndReleaseFn>(
        "combase.dll", "CoGetInterfaceAndReleaseStream");
    auto Marshal = resolve<MarshalFn>("ole32.dll", "CoMarshalInterface");
    auto Unmarshal = resolve<UnmarshalFn>("ole32.dll", "CoUnmarshalInterface");
    auto ReleaseData =
        resolve<ReleaseDataFn>("ole32.dll", "CoReleaseMarshalData");
    auto SizeMax = resolve<SizeMaxFn>("ole32.dll", "CoGetMarshalSizeMax");
    auto CreateStream =
        resolve<CreateStreamFn>("ole32.dll", "CreateStreamOnHGlobal");
    CHECK(MarshalIT && GetAndRelease && Marshal && Unmarshal && ReleaseData &&
              SizeMax && CreateStream,
          "resolve marshal fns");
    auto seek0 = [](void* stm) {
      void** vtbl = *(void***)stm;
      ((SeekFn)vtbl[5])(stm, 0, 0, nullptr);
    };
    auto release_unk = [](void* p) {
      void** vtbl = *(void***)p;
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(p);
    };

    // Interthread round-trip: QI + refcount + identity, exact counts.
    fake2 obj = {g_fake2_vtbl, 1};
    void* stm = nullptr;
    CHECK(MarshalIT(kIidCustom, &obj, &stm) == kS_OK && stm != nullptr &&
              stm != (void*)&obj,
          "interthread marshal returns a real stream, not the object");
    CHECK(obj.ref == 3, "marshal packet holds iface+identity refs (1->3)");
    void* got = nullptr;
    CHECK(GetAndRelease(stm, kIidIUnknown, &got) == kS_OK && got == &obj,
          "unmarshal QIs identity pointer back");
    CHECK(obj.ref == 2, "unmarshal: caller ref kept, packet refs released");
    release_unk(got);
    CHECK(obj.ref == 1, "caller release balances to owner ref");

    // Marshal of an unsupported IID fails and holds nothing.
    stm = (void*)0x1;
    CHECK(MarshalIT(kIidBad, &obj, &stm) == kENoInterface && stm == nullptr,
          "marshal bad IID -> E_NOINTERFACE, no stream");
    CHECK(obj.ref == 1, "failed marshal holds no refs");

    // CoMarshalInterface/CoUnmarshalInterface over an HGLOBAL stream.
    void* stm2 = nullptr;
    CHECK(CreateStream(nullptr, 1, &stm2) == kS_OK && stm2,
          "create HGLOBAL stream");
    u32 sz = 0;
    CHECK(SizeMax(&sz, kIidCustom, &obj, 3, nullptr, 0) == kS_OK && sz >= 32,
          "CoGetMarshalSizeMax in-process size");
    CHECK(SizeMax(&sz, kIidCustom, &obj, 2, nullptr, 0) ==
              (i32)0x80004001u,
          "CoGetMarshalSizeMax DIFFERENTMACHINE -> E_NOTIMPL (parked)");
    CHECK(Marshal(stm2, kIidCustom, &obj, 2, nullptr, 0) ==
              (i32)0x80004001u,
          "CoMarshalInterface DIFFERENTMACHINE -> E_NOTIMPL (parked)");
    CHECK(obj.ref == 1, "parked marshal holds no refs");
    CHECK(Marshal(stm2, kIidCustom, &obj, 0, nullptr, 0) == kS_OK,
          "CoMarshalInterface LOCAL ok");
    seek0(stm2);
    got = nullptr;
    CHECK(Unmarshal(stm2, kIidCustom, &got) == kS_OK && got == &obj,
          "CoUnmarshalInterface round-trip");
    release_unk(got);
    CHECK(obj.ref == 1, "stream marshal refs balance");
    release_unk(stm2);

    // Foreign/garbage packet: named fail, pointers never dereferenced.
    void* stm3 = nullptr;
    CreateStream(nullptr, 1, &stm3);
    u8 garbage[64];
    memset(garbage, 0xA5, sizeof(garbage));
    u32 written = 0;
    void** v3 = *(void***)stm3;
    ((WriteFn)v3[4])(stm3, garbage, sizeof(garbage), &written);
    seek0(stm3);
    got = (void*)0x1;
    CHECK(Unmarshal(stm3, kIidIUnknown, &got) == (i32)0x800401FDu &&
              got == nullptr,
          "foreign packet -> CO_E_OBJNOTCONNECTED");
    seek0(stm3);
    CHECK(ReleaseData(stm3) == (i32)0x800401FDu,
          "CoReleaseMarshalData foreign -> CO_E_OBJNOTCONNECTED");
    release_unk(stm3);

    // TABLESTRONG: unmarshal twice, refs live until ReleaseMarshalData.
    void* stm4 = nullptr;
    CreateStream(nullptr, 1, &stm4);
    CHECK(Marshal(stm4, kIidCustom, &obj, 3, nullptr, 1) == kS_OK,
          "TABLESTRONG marshal ok");
    CHECK(obj.ref == 3, "TABLESTRONG packet holds refs");
    seek0(stm4);
    void* got1 = nullptr;
    CHECK(Unmarshal(stm4, kIidCustom, &got1) == kS_OK && got1 == &obj,
          "TABLESTRONG unmarshal #1");
    seek0(stm4);
    void* got2 = nullptr;
    CHECK(Unmarshal(stm4, kIidIUnknown, &got2) == kS_OK && got2 == &obj,
          "TABLESTRONG unmarshal #2");
    CHECK(obj.ref == 5, "TABLESTRONG keeps packet refs across unmarshal");
    release_unk(got1);
    release_unk(got2);
    seek0(stm4);
    CHECK(ReleaseData(stm4) == kS_OK, "CoReleaseMarshalData table packet");
    CHECK(obj.ref == 1, "ReleaseMarshalData drops packet refs");
    release_unk(stm4);
  }

  // --- CoCreateInstanceEx / agile / FTM / error-info / blanket -----------
  {
    using CreateExFn = i32 (TRT_GUEST_ABI*)(const void*, void*, u32, void*,
                                            u32, void*);
    auto CreateEx = resolve<CreateExFn>("ole32.dll", "CoCreateInstanceEx");
    CHECK(CreateEx != nullptr, "resolve CoCreateInstanceEx");
    struct multi_qi {
      const void* pIID;
      void* pItf;
      i32 hr;
      u32 pad;
    };
    multi_qi mq[2] = {{kIidIUnknown, nullptr, -1, 0},
                      {kIidIClassFactory, nullptr, -1, 0}};
    // Personality (registered above) answers IUnknown only.
    CHECK(CreateEx(kTestClsid, nullptr, 1, nullptr, 2, mq) ==
              (i32)0x00080012,
          "CoCreateInstanceEx partial -> CO_S_NOTALLINTERFACES");
    CHECK(mq[0].hr == kS_OK && mq[0].pItf != nullptr,
          "CoCreateInstanceEx MULTI_QI[0] ok");
    CHECK(mq[1].hr == kENoInterface && mq[1].pItf == nullptr,
          "CoCreateInstanceEx MULTI_QI[1] E_NOINTERFACE");
    if (mq[0].pItf) {
      void** vtbl = *(void***)mq[0].pItf;
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(mq[0].pItf);
    }
    multi_qi mq1[1] = {{kIidIUnknown, nullptr, -1, 0}};
    CHECK(CreateEx(kTestClsid, nullptr, 1, nullptr, 1, mq1) == kS_OK &&
              mq1[0].pItf != nullptr,
          "CoCreateInstanceEx single ok");
    if (mq1[0].pItf) {
      void** vtbl = *(void***)mq1[0].pItf;
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(mq1[0].pItf);
    }
    // Remote server name parks named, never fake-local.
    u16 host[16];
    wide_from_ascii("otherhost", host, 16);
    u8 server_info[32] = {};
    *(u16**)(server_info + 8) = host;
    multi_qi mq2[1] = {{kIidIUnknown, nullptr, -1, 0}};
    CHECK(CreateEx(kTestClsid, nullptr, 0x10, server_info, 1, mq2) ==
              (i32)0x800706BAu,
          "CoCreateInstanceEx remote -> RPC_S_SERVER_UNAVAILABLE");
    CHECK(mq2[0].pItf == nullptr, "remote create hands out nothing");

    // Agile reference: distinct object, Resolve QIs with a fresh ref.
    using AgileFn = i32 (TRT_GUEST_ABI*)(u32, const void*, void*, void**);
    auto Agile = resolve<AgileFn>("combase.dll", "RoGetAgileReference");
    fake2 obj = {g_fake2_vtbl, 1};
    void* agile = nullptr;
    CHECK(Agile && Agile(0, kIidCustom, &obj, &agile) == kS_OK && agile &&
              agile != (void*)&obj,
          "RoGetAgileReference returns IAgileReference object");
    CHECK(obj.ref == 2, "agile ref holds a QI'd ref");
    void** av = *(void***)agile;
    using ResolveFn = i32 (TRT_GUEST_ABI*)(void*, const void*, void**);
    void* resolved = nullptr;
    CHECK(((ResolveFn)av[3])(agile, kIidIUnknown, &resolved) == kS_OK &&
              resolved == &obj,
          "IAgileReference::Resolve QIs held object");
    CHECK(obj.ref == 3, "Resolve hands caller its own ref");
    ((u32(TRT_GUEST_ABI*)(void*))av[2])(agile);
    CHECK(obj.ref == 2, "agile release drops held ref");
    fake2_release(resolved);
    CHECK(obj.ref == 1, "agile refs balance");

    // FTM is a real IMarshal; its CLSID personality resolves too.
    using FtmFn = i32 (TRT_GUEST_ABI*)(void*, void**);
    auto Ftm = resolve<FtmFn>("ole32.dll", "CoCreateFreeThreadedMarshaler");
    void* ftm = nullptr;
    CHECK(Ftm && Ftm(nullptr, &ftm) == kS_OK && ftm, "create FTM");
    static const u8 kIidIMarshal[16] = {3, 0, 0, 0, 0, 0, 0, 0,
                                        0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    void* marshal_iface = nullptr;
    void** fv = *(void***)ftm;
    using QiFn = i32 (TRT_GUEST_ABI*)(void*, const void*, void**);
    CHECK(((QiFn)fv[0])(ftm, kIidIMarshal, &marshal_iface) == kS_OK &&
              marshal_iface == ftm,
          "FTM answers QI(IMarshal)");
    u8 unmarshal_clsid[16] = {};
    using GetClassFn = i32 (TRT_GUEST_ABI*)(void*, const void*, void*, u32,
                                            void*, u32, void*);
    CHECK(((GetClassFn)fv[3])(ftm, kIidCustom, &obj, 3, nullptr, 0,
                              unmarshal_clsid) == kS_OK &&
              unmarshal_clsid[0] == 0x2E,
          "FTM GetUnmarshalClass -> CLSID_InProcFreeMarshaler");
    using CreateFn = i32 (TRT_GUEST_ABI*)(const void*, void*, u32,
                                          const void*, void**);
    auto Create = resolve<CreateFn>("combase.dll", "CoCreateInstance");
    void* ftm2 = nullptr;
    CHECK(Create && Create(unmarshal_clsid, nullptr, 1, kIidIMarshal,
                           &ftm2) == kS_OK &&
              ftm2 != nullptr,
          "CoCreateInstance(CLSID_InProcFreeMarshaler, IMarshal) ok");
    if (ftm2) {
      void** v2 = *(void***)ftm2;
      ((u32(TRT_GUEST_ABI*)(void*))v2[2])(ftm2);
    }
    ((u32(TRT_GUEST_ABI*)(void*))fv[2])(marshal_iface);
    ((u32(TRT_GUEST_ABI*)(void*))fv[2])(ftm);

    // Error info: Set AddRefs, Get transfers, second Get is S_FALSE.
    using SetErrFn = i32 (TRT_GUEST_ABI*)(u32, void*);
    using GetErrFn = i32 (TRT_GUEST_ABI*)(u32, void**);
    auto SetErr = resolve<SetErrFn>("ole32.dll", "SetErrorInfo");
    auto GetErr = resolve<GetErrFn>("oleaut32.dll", "GetErrorInfo");
    fake2 err = {g_fake2_vtbl, 1};
    CHECK(SetErr && GetErr && SetErr(0, &err) == kS_OK && err.ref == 2,
          "SetErrorInfo AddRefs");
    fake2_release(&err);  // caller drops its own ref; store keeps it alive
    void* err_out = nullptr;
    CHECK(GetErr(0, &err_out) == kS_OK && err_out == &err && err.ref == 1,
          "GetErrorInfo transfers stored ref");
    void* err_out2 = (void*)0x1;
    CHECK(GetErr(0, &err_out2) == kS_FALSE && err_out2 == nullptr,
          "second GetErrorInfo S_FALSE null");
    fake2_release(err_out);

    // Proxy blanket query defaults + spy cookies + MTA usage.
    using QueryBlanketFn = i32 (TRT_GUEST_ABI*)(void*, u32*, u32*, u16**,
                                                u32*, u32*, void**, u32*);
    auto QueryBlanket =
        resolve<QueryBlanketFn>("ole32.dll", "CoQueryProxyBlanket");
    u32 authn = 0, authz = 9, level = 0, imp = 0, caps = 9;
    u16* princ = (u16*)0x1;
    void* auth_info = (void*)0x1;
    CHECK(QueryBlanket &&
              QueryBlanket(&obj, &authn, &authz, &princ, &level, &imp,
                           &auth_info, &caps) == kS_OK &&
              authn == 10 && level == 2 && imp == 3 && princ == nullptr,
          "CoQueryProxyBlanket in-process defaults");
    using SpyFn = i32 (TRT_GUEST_ABI*)(void*, u64*);
    auto Spy = resolve<SpyFn>("combase.dll", "CoRegisterInitializeSpy");
    u64 cookie1 = 0, cookie2 = 0;
    CHECK(Spy && Spy(&obj, &cookie1) == kS_OK &&
              Spy(&obj, &cookie2) == kS_OK && cookie1 != 0 &&
              cookie2 != cookie1,
          "CoRegisterInitializeSpy unique cookies");
    using MtaIncFn = i32 (TRT_GUEST_ABI*)(void**);
    using MtaDecFn = i32 (TRT_GUEST_ABI*)(void*);
    auto MtaInc = resolve<MtaIncFn>("ole32.dll", "CoIncrementMTAUsage");
    auto MtaDec = resolve<MtaDecFn>("combase.dll", "CoDecrementMTAUsage");
    void* mta_cookie = nullptr;
    CHECK(MtaInc && MtaDec && MtaInc(&mta_cookie) == kS_OK && mta_cookie &&
              MtaDec(mta_cookie) == kS_OK,
          "CoIncrement/DecrementMTAUsage cookie round-trip");
    CHECK(MtaDec(nullptr) == kEInvalidArg,
          "CoDecrementMTAUsage null -> E_INVALIDARG");
  }

  printf("test_com: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
