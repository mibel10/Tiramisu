// tiramisu/src/trt/bridge_nvapi.cpp
// Honest GPU-vendor stub modules: nvapi.dll, nvml.dll, atiadlxx.dll (and the
// x64 atiadlxy.dll name). See bridge_nvapi.h.
//
// The rule for this whole file: every export logs ONCE, then returns its
// real not-available code. No invented hardware, no fake success — engines
// that probe these DLLs get the same outcome they would on a machine
// without the vendor driver: a clean, named bail-out.
//
//   nvapi.dll   NvAPI_Initialize -> NVAPI_NVIDIA_NOT_FOUND (-160)
//               NvAPI_QueryInterface(id) -> NULL (engines bail on NULL)
//               NvAPI_Unload -> NVAPI_API_NOT_INITIALIZED (-178)
//   nvml.dll    nvmlInit / nvmlInit_v2 / nvmlShutdown
//               nvmlDeviceGetHandleByIndex[_v2]
//                 -> NVML_ERROR_NOT_SUPPORTED (9)
//   atiadl*.dll ADL2_* / ADL_* -> ADL_ERR_NOT_SUPPORTED (-9)
#include "bridge_nvapi.h"
#include "trt.h"

#include <stdio.h>
#include <string.h>

#include <atomic>

namespace {
void nvlog(const char* s) { trt_core_log(s); }
}  // namespace

extern "C" {

// ---- nvapi.dll -------------------------------------------------------------
// Real nvapi.dll exports the NvAPI_* gateway (QueryInterface hands out every
// other entry point). Initialize failing with NVIDIA_NOT_FOUND is the exact
// signal engines check before touching anything else.
i32 TRT_STDCALL trt_NvAPI_Initialize(void) {
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("nvapi: NvAPI_Initialize -> NVAPI_NVIDIA_NOT_FOUND (-160): not "
          "available on Xbox, honest stub");
  }
  return -160;
}

i32 TRT_STDCALL trt_NvAPI_Unload(void) {
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("nvapi: NvAPI_Unload -> NVAPI_API_NOT_INITIALIZED (-178) (never "
          "initialized)");
  }
  return -178;
}

void* TRT_STDCALL trt_NvAPI_QueryInterface(u32 id) {
  char line[128];
  snprintf(line, sizeof(line),
           "nvapi: NvAPI_QueryInterface(id=0x%x) -> NULL (honest stub: no "
           "NVIDIA surface)", id);
  nvlog(line);
  return nullptr;  // engines bail cleanly on NULL
}

// ---- nvml.dll --------------------------------------------------------------
i32 TRT_STDCALL trt_nvmlInit_v2(void) {
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("nvml: nvmlInit_v2 -> NVML_ERROR_NOT_SUPPORTED (9): honest stub");
  }
  return 9;
}

i32 TRT_STDCALL trt_nvmlInit(void) { return trt_nvmlInit_v2(); }

i32 TRT_STDCALL trt_nvmlShutdown(void) {
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("nvml: nvmlShutdown -> NVML_ERROR_NOT_SUPPORTED (9): honest stub");
  }
  return 9;
}

i32 TRT_STDCALL trt_nvmlDeviceGetHandleByIndex_v2(u32 index, void* device) {
  if (device) *(void**)device = nullptr;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    char line[160];
    snprintf(line, sizeof(line),
             "nvml: nvmlDeviceGetHandleByIndex_v2(%u) -> "
             "NVML_ERROR_NOT_SUPPORTED (9): honest stub",
             index);
    nvlog(line);
  }
  return 9;
}

i32 TRT_STDCALL trt_nvmlDeviceGetHandleByIndex(u32 index, void* device) {
  return trt_nvmlDeviceGetHandleByIndex_v2(index, device);
}

// ---- atiadlxx.dll / atiadlxy.dll -------------------------------------------
// ADL codes: ADL_OK = 0, ADL_ERR_NOT_SUPPORTED = -9 (the code engines
// switch on to skip the AMD path).
i32 TRT_STDCALL trt_ADL2_Main_Control_Create(void* callback, i32 use_enum,
                                             void** context) {
  (void)callback; (void)use_enum; (void)context;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("atiadl: ADL2_Main_Control_Create -> ADL_ERR_NOT_SUPPORTED (-9): "
          "honest stub");
  }
  return -9;
}

i32 TRT_STDCALL trt_ADL2_Main_Control_Destroy(void* context) {
  (void)context;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("atiadl: ADL2_Main_Control_Destroy -> ADL_ERR_NOT_SUPPORTED (-9): "
          "honest stub");
  }
  return -9;
}

i32 TRT_STDCALL trt_ADL2_Adapter_NumberOfAdapters_Get(i32* out) {
  if (out) *out = 0;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("atiadl: ADL2_Adapter_NumberOfAdapters_Get -> "
          "ADL_ERR_NOT_SUPPORTED (-9): honest stub");
  }
  return -9;
}

i32 TRT_STDCALL trt_ADL_Adapter_NumberOfAdapters_Get(i32* out) {
  return trt_ADL2_Adapter_NumberOfAdapters_Get(out);
}

i32 TRT_STDCALL trt_ADL2_Adapter_AdapterInfo_Get(void* info, u32 size) {
  (void)info; (void)size;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("atiadl: ADL2_Adapter_AdapterInfo_Get -> ADL_ERR_NOT_SUPPORTED "
          "(-9): honest stub");
  }
  return -9;
}

// ---- amd_ags_x64.dll (AMD GPU Services) -----------------------------------
// Sekiro (and other AMD-tuned titles) probe AGS for display-mode / crossfire /
// driver-extension entry points. The console has no AMD driver surface of this
// kind (AGS is a Windows driver-extension SDK), so every entry point returns
// the AGS not-available code and clears output pointers. Honest stub: engines
// bail to their non-AGS path instead of guessing.
// AMD AGS 5.x signature:
//   AGSReturnCode agsInit(AGSContext** context, const AGSConfiguration* config,
//                         AGSGPUInfo* gpuInfo)
// Arg 2 is a READ-ONLY input config pointer — never write through it!
i32 TRT_STDCALL trt_agsInit(void* ctx, const void* config, void* gpuInfo) {
  (void)config; (void)gpuInfo;
  if (ctx) *(void**)ctx = nullptr;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("amd_ags: agsInit -> AGS_FAILURE (1) (honest stub: no AGS surface)");
  }
  return 1;  // AGS_FAILURE
}

i32 TRT_STDCALL trt_agsDeInit(void* ctx) {
  (void)ctx;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("amd_ags: agsDeInit -> AGS_FAILURE (1) (honest stub)");
  }
  return 1;
}

i32 TRT_STDCALL trt_agsSetDisplayMode(void* ctx, i32 displayIndex, i32 width,
                                      i32 height, i32 refreshRate, i32 flags) {
  (void)ctx; (void)displayIndex; (void)width; (void)height;
  (void)refreshRate; (void)flags;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("amd_ags: agsSetDisplayMode -> AGS_FAILURE (1) (honest stub)");
  }
  return 1;
}

// ---- run53 (Spider-Man): AGS DX11 extensions -------------------------------
// AMD AGS DX11 extensions have the same honest-stub shape as the DX12 ones
// above: the game must get AGS_FAILURE (1) so it takes its non-AGS path
// instead of dereferencing a garbage context out of the shared stub thunk.
// The three names the game imports (a direct count from the telemetry
// record, not from AMD's headers):
//   agsDriverExtensionsDX11_CreateDevice, _DestroyDevice, _SetMaxAsyncCompileQueueDepth
i32 TRT_STDCALL trt_agsDriverExtensionsDX11_CreateDevice(
    void* agsContext, void* dx11Device, void* dxgiDevice, void* desc,
    void** outDx11Device, void** outDx11DeviceContext, void** outDx11ImmediateContext) {
  (void)agsContext; (void)dx11Device; (void)dxgiDevice; (void)desc;
  (void)outDx11Device; (void)outDx11DeviceContext; (void)outDx11ImmediateContext;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("amd_ags: agsDriverExtensionsDX11_CreateDevice -> AGS_FAILURE (1) (honest stub)");
  }
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX11_DestroyDevice(void* device) {
  (void)device;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("amd_ags: agsDriverExtensionsDX11_DestroyDevice -> AGS_FAILURE (1) (honest stub)");
  }
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX11_SetMaxAsyncCompileQueueDepth(
    void* context, u32 queueDepth) {
  (void)context; (void)queueDepth;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("amd_ags: agsDriverExtensionsDX11_SetMaxAsyncCompileQueueDepth -> AGS_FAILURE (1) (honest stub)");
  }
  return 1;  // AGS_FAILURE
}

// ---- TLOU: AGS DX12 extensions + agsCheckDriverVersion --------------------
// The Last of Us Part I imports agsDriverExtensionsDX12_* and
// agsCheckDriverVersion from amd_ags_x64.dll; only the DX11 set above was
// registered, so those imports dangled. Same honest shape as DX11: the
// console has no AMD driver-extension surface, every entry point returns
// AGS_FAILURE (1) and engines take their non-AGS path. AGS is __cdecl, so
// a generic argument list is ABI-safe on both x64 and x86.
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_CreateDevice(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_CreateDevice -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_DestroyDevice(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_DestroyDevice -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_PushMarker(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_PushMarker -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_PopMarker(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_PopMarker -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_SetMarker(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_SetMarker -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_SetMaxAsyncCompileQueueDepth(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_SetMaxAsyncCompileQueueDepth -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_SetDiskShaderCacheEnabled(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_SetDiskShaderCacheEnabled -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_SetMaxAsyncCompileThreadCount(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_SetMaxAsyncCompileThreadCount -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_NotifyResourceBeginWrites(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_NotifyResourceBeginWrites -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsDriverExtensionsDX12_NotifyResourceEndWrites(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    nvlog("amd_ags: agsDriverExtensionsDX12_NotifyResourceEndWrites -> AGS_FAILURE (1) (honest stub)");
  return 1;  // AGS_FAILURE
}
i32 TRT_STDCALL trt_agsCheckDriverVersion(const char* reported,
                                          unsigned required) {
  (void)reported; (void)required;
  static std::atomic<char> once{0};
  if (!once.exchange(1)) {
    nvlog("amd_ags: agsCheckDriverVersion -> AGS_FAILURE (1) (honest stub)");
  }
  return 1;  // AGS_FAILURE: no AMD driver version to check against
}

// ---- registration ----------------------------------------------------------
static const trt_named_fn k_nvapi_fns[] = {
    {"NvAPI_Initialize", (void*)&trt_NvAPI_Initialize},
    {"NvAPI_Unload", (void*)&trt_NvAPI_Unload},
    {"NvAPI_QueryInterface", (void*)&trt_NvAPI_QueryInterface},
    {"nvapi_QueryInterface", (void*)&trt_NvAPI_QueryInterface},
};

static const trt_named_fn k_nvml_fns[] = {
    {"nvmlInit", (void*)&trt_nvmlInit},
    {"nvmlInit_v2", (void*)&trt_nvmlInit_v2},
    {"nvmlShutdown", (void*)&trt_nvmlShutdown},
    {"nvmlDeviceGetHandleByIndex", (void*)&trt_nvmlDeviceGetHandleByIndex},
    {"nvmlDeviceGetHandleByIndex_v2",
     (void*)&trt_nvmlDeviceGetHandleByIndex_v2},
};

static const trt_named_fn k_atiadl_fns[] = {
    {"ADL2_Main_Control_Create", (void*)&trt_ADL2_Main_Control_Create},
    {"ADL2_Main_Control_Destroy", (void*)&trt_ADL2_Main_Control_Destroy},
    {"ADL2_Adapter_NumberOfAdapters_Get",
     (void*)&trt_ADL2_Adapter_NumberOfAdapters_Get},
    {"ADL_Adapter_NumberOfAdapters_Get",
     (void*)&trt_ADL_Adapter_NumberOfAdapters_Get},
    {"ADL2_Adapter_AdapterInfo_Get", (void*)&trt_ADL2_Adapter_AdapterInfo_Get},
};

static int TRT_GUEST_ABI trt_agsDriverExtensionsDX11_SetDiskShaderCacheEnabled(
    void* /*ctx*/, int /*enable*/) {
  return 1;  // AGS_FAILURE
}
static int TRT_GUEST_ABI trt_agsDriverExtensionsDX11_SetMaxAsyncCompileThreadCount(
    void* /*ctx*/, u32 /*count*/) {
  return 1;  // AGS_FAILURE
}

int trt_bridge_register_nvapi(void) {
  // nvapi: the real DLL exports the NvAPI_* gateway (capital N-v-A-P-I);
  // engines import those names, so that is the honest surface. Both nvapi.dll (x86)
  // and nvapi64.dll (x64) receive the honest table so 32-bit and 64-bit titles resolve cleanly.
  trt_module_register("nvapi.dll", TRT_ROUTE_BUILTIN, k_nvapi_fns,
                      (int)(sizeof(k_nvapi_fns) / sizeof(k_nvapi_fns[0])));
  trt_module_register("nvapi64.dll", TRT_ROUTE_BUILTIN, k_nvapi_fns,
                      (int)(sizeof(k_nvapi_fns) / sizeof(k_nvapi_fns[0])));
  trt_module_register("nvml.dll", TRT_ROUTE_BUILTIN, k_nvml_fns,
                      (int)(sizeof(k_nvml_fns) / sizeof(k_nvml_fns[0])));
  // AMD ADL ships two names: atiadlxx.dll (x86) and atiadlxy.dll (x64).
  // Both get the same honest table so either probe resolves.
  trt_module_register("atiadlxx.dll", TRT_ROUTE_BUILTIN, k_atiadl_fns,
                      (int)(sizeof(k_atiadl_fns) / sizeof(k_atiadl_fns[0])));
  trt_module_register("atiadlxy.dll", TRT_ROUTE_BUILTIN, k_atiadl_fns,
                      (int)(sizeof(k_atiadl_fns) / sizeof(k_atiadl_fns[0])));
  // AMD GPU Services (amd_ags_x64.dll / amd_ags_x86.dll) — Sekiro and other AMD-tuned titles.
  static const trt_named_fn k_amdags_fns[] = {
      {"agsInit", (void*)&trt_agsInit},
      {"agsDeInit", (void*)&trt_agsDeInit},
      {"agsInitialize", (void*)&trt_agsInit},
      {"agsDeInitialize", (void*)&trt_agsDeInit},
      {"agsSetDisplayMode", (void*)&trt_agsSetDisplayMode},
      // run53 (Spider-Man): AGS DX11 extensions (honest AGS_FAILURE stubs).
      {"agsDriverExtensionsDX11_CreateDevice", (void*)&trt_agsDriverExtensionsDX11_CreateDevice},
      {"agsDriverExtensionsDX11_DestroyDevice", (void*)&trt_agsDriverExtensionsDX11_DestroyDevice},
      {"agsDriverExtensionsDX11_SetMaxAsyncCompileQueueDepth", (void*)&trt_agsDriverExtensionsDX11_SetMaxAsyncCompileQueueDepth},
      {"agsDriverExtensionsDX11_SetDiskShaderCacheEnabled", (void*)&trt_agsDriverExtensionsDX11_SetDiskShaderCacheEnabled},
      {"agsDriverExtensionsDX11_SetMaxAsyncCompileThreadCount", (void*)&trt_agsDriverExtensionsDX11_SetMaxAsyncCompileThreadCount},
      {"agsDriverExtensionsDX12_CreateDevice", (void*)&trt_agsDriverExtensionsDX12_CreateDevice},
      {"agsDriverExtensionsDX12_DestroyDevice", (void*)&trt_agsDriverExtensionsDX12_DestroyDevice},
      {"agsDriverExtensionsDX12_PushMarker", (void*)&trt_agsDriverExtensionsDX12_PushMarker},
      {"agsDriverExtensionsDX12_PopMarker", (void*)&trt_agsDriverExtensionsDX12_PopMarker},
      {"agsDriverExtensionsDX12_SetMarker", (void*)&trt_agsDriverExtensionsDX12_SetMarker},
      {"agsDriverExtensionsDX12_SetMaxAsyncCompileQueueDepth", (void*)&trt_agsDriverExtensionsDX12_SetMaxAsyncCompileQueueDepth},
      {"agsDriverExtensionsDX12_SetDiskShaderCacheEnabled", (void*)&trt_agsDriverExtensionsDX12_SetDiskShaderCacheEnabled},
      {"agsDriverExtensionsDX12_SetMaxAsyncCompileThreadCount", (void*)&trt_agsDriverExtensionsDX12_SetMaxAsyncCompileThreadCount},
      {"agsDriverExtensionsDX12_NotifyResourceBeginWrites", (void*)&trt_agsDriverExtensionsDX12_NotifyResourceBeginWrites},
      {"agsDriverExtensionsDX12_NotifyResourceEndWrites", (void*)&trt_agsDriverExtensionsDX12_NotifyResourceEndWrites},
      {"agsCheckDriverVersion", (void*)&trt_agsCheckDriverVersion},
  };
  trt_module_register("amd_ags_x64.dll", TRT_ROUTE_BUILTIN, k_amdags_fns,
                      (int)(sizeof(k_amdags_fns) / sizeof(k_amdags_fns[0])));
  trt_module_register("amd_ags_x86.dll", TRT_ROUTE_BUILTIN, k_amdags_fns,
                      (int)(sizeof(k_amdags_fns) / sizeof(k_amdags_fns[0])));
  return 0;
}

}  // extern "C"
