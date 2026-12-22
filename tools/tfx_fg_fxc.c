// tiramisu/tools/tfx_fg_fxc.c
// Build-time HLSL -> DXBC compiler harness for the TFX frame-generation
// kernels (tools/gen_tfx_fg_dxbc.py drives it). Cross-compiled with mingw
// and run under Wine; D3DCompile comes from d3dcompiler_47.dll — either a
// native Microsoft DLL placed next to this exe (preferred: byte-identical
// to fxc.exe output) or Wine's builtin (vkd3d-shader) implementation.
//
// Why: the Xbox UWP runtime D3DCompile path fails on tfx_fg.hlsl's
// optical-flow compute kernels (generated frames stay zero), so the host
// ships precompiled DXBC and only falls back to runtime HLSL compile if
// CreateComputeShader rejects a blob.
//
// Usage: tfx_fg_fxc.exe <hlsl-file> <pass-macro> <out.cso>
// Run with cwd = src/trt/fsr3_fg so the standard file-include resolver
// finds the vendored FidelityFX headers by their relative paths.
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef struct ID3DBlob ID3DBlob;
struct ID3DBlobVtbl {
  HRESULT(WINAPI* QueryInterface)(ID3DBlob*, const void*, void**);
  ULONG(WINAPI* AddRef)(ID3DBlob*);
  ULONG(WINAPI* Release)(ID3DBlob*);
  LPVOID(WINAPI* GetBufferPointer)(ID3DBlob*);
  SIZE_T(WINAPI* GetBufferSize)(ID3DBlob*);
};
struct ID3DBlob { const struct ID3DBlobVtbl* lpVtbl; };

typedef struct { LPCSTR Name; LPCSTR Definition; } D3D_SHADER_MACRO_;
typedef HRESULT(WINAPI* PFN_D3DCompileFromFile)(
    LPCWSTR, const D3D_SHADER_MACRO_*, void*, LPCSTR, LPCSTR, UINT, UINT,
    ID3DBlob**, ID3DBlob**);

int main(int argc, char** argv) {
  if (argc != 4) {
    fprintf(stderr, "usage: %s <hlsl-file> <pass-macro> <out.cso>\n", argv[0]);
    return 2;
  }
  HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
  if (!dll) {
    fprintf(stderr, "LoadLibrary d3dcompiler_47.dll failed (%lu)\n",
            (unsigned long)GetLastError());
    return 2;
  }
  PFN_D3DCompileFromFile compile_from_file =
      (PFN_D3DCompileFromFile)GetProcAddress(dll, "D3DCompileFromFile");
  if (!compile_from_file) {
    fprintf(stderr, "d3dcompiler_47.dll has no D3DCompileFromFile export\n");
    return 2;
  }
  wchar_t hlsl_w[1024];
  if (!MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, hlsl_w, 1024)) return 2;

  const D3D_SHADER_MACRO_ macros[] = {{argv[2], "1"}, {NULL, NULL}};
  ID3DBlob* code = NULL;
  ID3DBlob* errors = NULL;
  // D3D_COMPILE_STANDARD_FILE_INCLUDE == (ID3DInclude*)1.
  // Flags: D3DCOMPILE_OPTIMIZATION_LEVEL3 (0x8000); entry/profile match the
  // runtime path in swapchain.cpp compile_tfx_cs ("CS", "cs_5_0").
  const HRESULT hr = compile_from_file(hlsl_w, macros, (void*)1, "CS",
                                       "cs_5_0", 0x8000, 0, &code, &errors);
  if (FAILED(hr) || !code) {
    fprintf(stderr, "%s: D3DCompileFromFile failed hr=0x%08lx\n%s\n", argv[2],
            (unsigned long)hr,
            errors ? (const char*)errors->lpVtbl->GetBufferPointer(errors)
                   : "(no diagnostic)");
    return 1;
  }
  const unsigned char* bytes = code->lpVtbl->GetBufferPointer(code);
  const SIZE_T size = code->lpVtbl->GetBufferSize(code);
  if (size < 32 || memcmp(bytes, "DXBC", 4) != 0) {
    fprintf(stderr, "%s: compiler output is not a DXBC container (%u bytes)\n",
            argv[2], (unsigned)size);
    return 1;
  }
  FILE* out = fopen(argv[3], "wb");
  if (!out || fwrite(bytes, 1, size, out) != size || fclose(out) != 0) {
    fprintf(stderr, "%s: cannot write %s\n", argv[2], argv[3]);
    return 1;
  }
  printf("%s OK %u bytes\n", argv[2], (unsigned)size);
  return 0;
}
