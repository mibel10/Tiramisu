// tiramisu/src/guest/guest_realload.c
// The load path a REAL PC game walks, not a skeleton:
//
//   1. api-ms-win-core-synch-l1-2-0.dll!WaitOnAddress
//      -> contract name, not a file. Must redirect to the DLL that
//         implements it (kernel32) and still reach a real function.
//   2. api-ms-win-core-winrt-l1-1-0.dll!WindowsCreateString
//      -> contract name -> combase.dll (console real).
//   3. advapi32.dll!RegOpenKeyExW
//      -> no console equivalent yet: must BIND (game still boots) and
//         fail visibly at the call site (never a silent success).
//   4. d3dcompiler_47.dll!D3DCompile (DELAY-loaded)
//      -> delay import: armed lazy at load, binds at first call via the
//         SYSTEM loader; the load must NOT die because an optional DLL
//         is missing (absence fails at first call, as on Windows).
//   5. kernel32.dll!SetLastError/GetLastError (DELAY-loaded)
//      -> a delay import that RESOLVES: the lazily bound IAT slots must
//         reach the real bridge implementation (set a value, read it back),
//         not a stub that returns 0.
//
// Returns a bitmask the host test asserts exactly.
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned long long u64;
typedef long long i64;
typedef int i32;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

// api-set contract: kernel32 family
__attribute__((dllimport)) i32 GSTD WaitOnAddress(const void* addr, u32 ms,
                                                  u32 flags);
__attribute__((dllimport)) void GSTD WakeByAddress(const void* addr);
__attribute__((dllimport)) void GSTD WakeByAddressAll(const void* addr);
// api-set contract: combase family (real WinRT 3-arg ABI)
__attribute__((dllimport)) i32 GSTD WindowsCreateString(const u16* src,
                                                        u32 len,
                                                        void** out_hstr);
__attribute__((dllimport)) i32 GSTD WindowsDeleteString(void* hstr);
// advapi32: registry (STUB today)
__attribute__((dllimport)) i32 GSTD RegOpenKeyExW(void* key, const u16* sub,
                                                   u32 opts, void* sam,
                                                   void** out);
// d3dcompiler_47: DELAY-loaded. Real signature returns HRESULT
// (ID3DBlob** out-params), so the honest-fail thunk answers E_NOTIMPL.
__attribute__((dllimport)) i32 GSTD D3DCompile(const void* src, u64 len,
                                                  const void* name,
                                                  void* defines, void* include,
                                                  void* pch, u32 flags,
                                                  void** code, void** errors);

// kernel32: DELAY-loaded but resolvable (real bridge implementation)
__attribute__((dllimport)) void GSTD SetLastError(u32 err);
__attribute__((dllimport)) u32 GSTD GetLastError(void);

u32 GSTD real_load_boot(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // 1. contract -> kernel32: the call must reach the real function
  const u32 r1 = (u32)WaitOnAddress((const void*)0x1234, 0, 1);
  bits |= (r1 == 0) ? 0x1u : 0u;      // WAIT_OK

  // 2. contract -> combase: the call must reach the real WinRT HSTRING bridge
  static const u16 src[] = {'h', 'i', 0};
  void* s = (void*)0;
  const i32 hr2 = WindowsCreateString(src, 2, &s);
  const i32 hr2d = s ? WindowsDeleteString(s) : -1;
  bits |= (hr2 == 0 && s != (void*)0 && hr2d == 0) ? 0x2u : 0u;

  // 3. advapi32: the registry bridge answers with a NAMED error for a bad
  //    handle - a failure, not a silent success
  void* hkey = (void*)0;
  const i32 r3 = RegOpenKeyExW((void*)0, (const u16[]){'S', 'o', 'f', 't', 0},
                               0, (void*)0, &hkey);
  bits |= (r3 == 6 /*ERROR_INVALID_HANDLE*/) ? 0x4u : 0u;

  // 4. delay import: must not kill the load; calling it must be visible
  void* code = (void*)0;
  void* errs = (void*)0;
  const i32 r4 = D3DCompile(src, 4, (void*)0, (void*)0, (void*)0, (void*)0, 0,
                            &code, &errs);
  bits |= (r4 == (i32)0x80004001 /*E_NOTIMPL*/) ? 0x8u : 0u;

  // 5. resolvable delay import: must reach the REAL implementation
  SetLastError(0x1234ABCDu);
  bits |= (GetLastError() == 0x1234ABCDu) ? 0x10u : 0u;

  return 0x5A000000u | bits;
}
