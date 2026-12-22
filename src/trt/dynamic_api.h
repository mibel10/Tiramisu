// tiramisu/src/trt/dynamic_api.h
// Honest-fail thunking for unresolved imports (R1, 2026-12-22).
//
// An import no bridge, native DLL, or console SYSTEM DLL resolved is bound
// to a named thunk that FAILS honestly at call time: NULL handle, FALSE,
// E_NOTIMPL, or the middleware family's documented failure code. It never
// synthesizes success (no pseudo-handles, no SteamAPI_Init -> true, no
// universal COM object answering S_OK to any IID). Binding still happens
// so optional imports do not kill the load; the failure is named in the
// log at bind time and at call time, and telemetry records the import in
// missing_imports + last_events (imp:/honestfail: mod!sym).
//
// Exceptions that must never even bind are unchanged: strict mode and
// runtime-depot modules (loader-side), and UnityPlayer!UnityMain[2]
// (choke point in trt_dynamic_synthesize_api).
#ifndef TIRAMISU_DYNAMIC_API_H
#define TIRAMISU_DYNAMIC_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bind an honest-fail thunk for unmapped module!symbol (or ordinal).
// Returns nullptr only for engine entrypoints (UnityMain) or when no
// thunk backend is initialized; the loader then fails the import by name.
void* trt_dynamic_synthesize_api(const char* module, const char* symbol, uint16_t ordinal);

// Documented failure return for module!symbol, deduced from the API
// family's calling convention where knowable (HRESULT E_NOTIMPL, FALSE,
// NULL/INVALID_HANDLE_VALUE, FMOD_ERR_UNSUPPORTED, AK_Fail,
// EOS_NotConfigured, NVAPI_*_NOT_*, AGS_FAILURE, TBS_E_TPM_NOT_FOUND...).
// Unknown symbols return 0 (FALSE/NULL), never a success value.
uint64_t trt_dynamic_honest_fail_return(const char* module, const char* symbol);

// Legacy name, kept for existing callers/tests. Same honest-fail value;
// the old success-inference semantics are gone.
uint64_t trt_dynamic_deduce_return_val(const char* module, const char* symbol);

// Deduces stdcall argument count (number of 32-bit stack dwords to clean).
// ABI necessity for PE32 dispatch, not a success claim.
int trt_dynamic_deduce_arg_count(const char* module, const char* symbol);

// Check if a symbol was bound to an honest-fail thunk this launch.
// (Legacy name; "synthesized" now means honest-fail bound.)
int trt_dynamic_is_synthesized(const char* module, const char* symbol);

// 1 when the module is a known anti-cheat / DRM / copy-protection module.
// Those are NOT SUPPORTED plainly: never shimmed, emulated, or
// fake-succeeded; the bind log and telemetry say so by name.
int trt_dynamic_is_not_supported_module(const char* module);

// Reset per-launch honest-fail symbol log deduplication state.
void trt_dynamic_reset(void);

// 1 when module!symbol is an engine entry point that must never be bound to a
// thunk (UnityPlayer.dll!UnityMain / UnityMain2). A thunked UnityMain
// returns failure, so the Unity launcher EXE exits while UnityPlayer.dll
// was never loaded; the import must fail by name instead.
int trt_dynamic_is_engine_entrypoint(const char* module, const char* symbol);

#ifdef __cplusplus
}
#endif

#endif // TIRAMISU_DYNAMIC_API_H
