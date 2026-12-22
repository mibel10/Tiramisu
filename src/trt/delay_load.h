// tiramisu/src/trt/delay_load.h
// Delay-load (delayimp) semantics: lazy binding, __delayLoadHelper2,
// notification/failure hooks, honest unload.
//
// The loader arms each PE64 delay-import IAT slot with a per-slot lazy
// trampoline at map time WITHOUT resolving the symbol, loading the delay
// DLL, or running its DllMain. The first call through the slot resolves
// through the same resolver the static binder uses (so API-set contracts
// and forwarded exports behave exactly as they do for static imports,
// just deferred), patches the IAT slot to the real function, sets the
// descriptor module-handle slot, and tail-jumps to the real function.
// Later calls go direct. A missing DLL/proc is a call-time failure, never
// a load-time one: the failure hook runs first, and if it does not supply
// a substitute the MSVC delay-load SEH exception is raised
// (0xC06D007E ERROR_MOD_NOT_FOUND / 0xC06D007F ERROR_PROC_NOT_FOUND with a
// DelayLoadInfo pointer in the exception argument). The slot stays armed
// after a failure, so a later call retries.
//
// Hook variables: guests that import __pfnDliNotifyHook2 /
// __pfnDliFailureHook2 from delayimp.dll write through to the variables
// below and are honored. A guest with its own statically linked delayimp
// copy keeps its hooks in its own image where this layer cannot see them;
// that copy's helper still works through LoadLibrary/GetProcAddress, but
// our trampolines cannot call hooks we cannot reach. Stated, not faked.
//
// PE32: delay traps arm unresolved at load and resolve on first dispatch
// (see trt_pe32_delay_resolve). Guest-code hooks and SEH raise are not
// reachable from the x86 dispatcher without disproportionate work; a
// missing PE32 delay import is a named honest-fail return at call time
// and stays retryable.
#ifndef TIRAMISU_DELAY_LOAD_H
#define TIRAMISU_DELAY_LOAD_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// dliNotify values (delayimp.h). The hook receives one of these plus a
// filled trt_delay_load_info (layout-identical to DelayLoadInfo).
enum {
  TRT_DLI_START_PROCESSING = 0,
  TRT_DLI_NOTE_PRE_LOAD_LIBRARY = 1,
  TRT_DLI_NOTE_PRE_GET_PROC_ADDRESS = 2,
  TRT_DLI_NOTE_END_PROCESSING = 3,
  TRT_DLI_FAIL_LOAD_LIB = 4,
  TRT_DLI_FAIL_GET_PROC = 5
};

typedef struct trt_delay_load_proc {
  u32 f_import_by_name;  // BOOL
  union {
    const char* sz_import_name;
    u32 dw_ordinal;
  };
} trt_delay_load_proc;

typedef struct trt_delay_load_info {
  u32 cb;
  const void* pidd;        // PCImgDelayDescr (guest descriptor)
  void** ppfn;             // FARPROC* IAT slot being bound
  const char* sz_dll;
  trt_delay_load_proc dlp;
  void* hmod_cur;          // HMODULE, NULL until the DLL is loaded
  void* pfn_cur;           // FARPROC, NULL until the proc is resolved
  u32 dw_last_error;
} trt_delay_load_info;

// Hook variables exported as delayimp.dll data. Guest writes a
// PfnDliHook (FARPROC (*)(unsigned, DelayLoadInfo*)) here.
extern void* trt_pfn_dli_notify_hook2;
extern void* trt_pfn_dli_failure_hook2;

// FARPROC __delayLoadHelper2(const ImgDelayDescr* desc, FARPROC* addr):
// bind one delay slot now (idempotent when already bound), patch *addr,
// set the module-handle slot, return the proc. Failure: failure hook,
// then the delay-load SEH exception (see header comment).
void* TRT_STDCALL trt_delay_load_helper2(const void* desc, void** addr);

// BOOL __FUnloadDelayLoadedDLL2(LPCSTR szDll): reset that module's delay
// IAT slots to their lazy trampolines and clear the module-handle slot,
// so the next call re-resolves. Returns TRUE only when the delay-loaded
// state was fully undone (bridge/synthetic module, or hook-supplied
// proc). A mapped guest DLL stays mapped for the process lifetime (the
// images registry never unloads), so for a guest image the slots reset
// but the return is FALSE and the log says why -- never a fake TRUE.
// FALSE also when the module was never delay-loaded.
int TRT_STDCALL trt_f_unload_delay_loaded_dll2(const char* dll);

// HRESULT __HrLoadAllImportsForDll(LPCSTR szDll): bind every armed delay
// slot of the module now. S_OK when all bind; HRESULT_FROM_WIN32(126/127)
// naming the first failure kind otherwise. No SEH raise on this path.
int TRT_STDCALL trt_hr_load_all_imports_for_dll(const char* dll);

// Test-only: disable the SEH raise on delay failure (the slot then
// returns a named honest-fail thunk for that call and stays armed), so
// synthetic tests can assert the failure path without terminating the
// test process. Default enabled; production code never calls this.
void trt_delayload_set_raise_for_test(int enable);

// PE32 delay traps: 1 when trap `index` is a delay-import binding.
int trt_pe32_trap_is_delay(int index);
// Resolve a PE32 delay trap at first dispatch: patches the trap host_fn
// and returns it, or NULL (named log, trap stays unresolved/retryable).
void* trt_pe32_delay_resolve(int index);
// Host pointer inside a mapped PE32 image -> guest VA (1 on success).
int trt_pe32_guest_va_for_host(void* host_fn, u32* out_va);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_DELAY_LOAD_H
