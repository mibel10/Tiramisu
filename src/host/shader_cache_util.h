// tiramisu/src/host/shader_cache_util.h
// On-disk D3DCompile bytecode caching for GL, Vulkan, and D3D9 backends.
// Eliminates repetitive shader compile stutters on AMD Jaguar CPU cores.
//
// The key, blob check, counters, and prune live in hlsl_cache_core.h (pure,
// offline-tested). This header is only the d3dcompiler glue: look the entry
// up by a key over (format version, target, entry point, flags, source),
// serve it if it still looks like a DXBC container, otherwise compile and
// store it. Entries share LocalState\cache\shaders with the SPIR-V cache;
// the hlsl_*.cso naming keeps the two prunes out of each other's files.
#pragma once

#if defined(_WIN32)
#include <windows.h>
#endif
#include <d3dcompiler.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "hlsl_cache_core.h"
#include "settings.h"

// Perf counters (audit fix #1); weak so offline TUs need no host telemetry.
extern "C" void trt_telemetry_perf_shader(uint64_t duration_us, int ok)
    __attribute__((weak));
extern "C" void trt_telemetry_perf_shader_cache(int hit)
    __attribute__((weak));

namespace longan {

inline bool d3d_compile_cached(const char* src, size_t len, const char* target,
                               const char* entry, ID3DBlob** out_code) {
  if (!src || !len || !out_code) return false;
  *out_code = nullptr;

  const char* ep = (entry && *entry) ? entry : "main";
  // Compile flags are part of the key even though they are 0 today: the day
  // a caller needs D3DCOMPILE_OPTIMIZATION_LEVEL3, its bytecode must not
  // alias the unoptimized entry.
  constexpr uint32_t k_compile_flags = 0;

  const char* cache_dir = trt_settings_shader_cache_dir();
  const bool cache_enabled =
      trt_settings_shader_cache() && cache_dir && *cache_dir;

  std::string cso_path;
  wchar_t cso_path_w[512] = {0};
  if (cache_enabled) {
    const uint64_t key = hlsl_cache_key(target, ep, k_compile_flags, src, len);
    cso_path = hlsl_cache_join_path(cache_dir,
                                    hlsl_cache_entry_name(key).c_str());
    swprintf(cso_path_w, 512, L"%hs", cso_path.c_str());

    ID3DBlob* cached = nullptr;
    if (SUCCEEDED(D3DReadFileToBlob(cso_path_w, &cached)) && cached) {
      if (hlsl_cache_blob_valid(cached->GetBufferPointer(),
                                cached->GetBufferSize())) {
        hlsl_cache_bump(k_hlsl_hits);
        if (trt_telemetry_perf_shader_cache) trt_telemetry_perf_shader_cache(1);
        *out_code = cached;
        return true;  // cache hit: no D3DCompile on the draw thread
      }
      // A half-written or stale entry is worse than a recompile: drop it so
      // the store below replaces it cleanly.
      cached->Release();
      DeleteFileW(cso_path_w);
      hlsl_cache_bump(k_hlsl_rejected);
    }
    hlsl_cache_bump(k_hlsl_misses);
    if (trt_telemetry_perf_shader_cache) trt_telemetry_perf_shader_cache(0);
  }

  ID3DBlob* code = nullptr;
  ID3DBlob* errs = nullptr;
  const auto perf_t0 = std::chrono::steady_clock::now();
  HRESULT hr = D3DCompile(src, len, nullptr, nullptr, nullptr, ep, target,
                          k_compile_flags, 0, &code, &errs);
  if (trt_telemetry_perf_shader) {
    trt_telemetry_perf_shader(
        static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - perf_t0)
                .count()),
        SUCCEEDED(hr) && code ? 1 : 0);
  }
  if (errs) errs->Release();

  if (SUCCEEDED(hr) && code) {
    if (cache_enabled && cso_path_w[0] &&
        code->GetBufferSize() <= k_hlsl_cache_entry_cap) {
      // Write to a temp name and rename over the entry, so a crash or a
      // second thread compiling the same shader never leaves a torn .cso
      // for the next launch to reject (or worse, half-serve).
      wchar_t tmp_path_w[520] = {0};
      swprintf(tmp_path_w, 520, L"%s.tmp", cso_path_w);
      if (SUCCEEDED(D3DWriteBlobToFile(code, tmp_path_w, FALSE)) &&
          MoveFileExW(tmp_path_w, cso_path_w, MOVEFILE_REPLACE_EXISTING)) {
        hlsl_cache_bump(k_hlsl_writes);
        if (hlsl_cache_prune_due()) {
          hlsl_cache_prune(cache_dir, k_hlsl_cache_total_cap,
                           cso_path.c_str());
        }
      } else {
        DeleteFileW(tmp_path_w);
      }
    }
    *out_code = code;
    return true;
  }
  return false;
}

}  // namespace longan
