// tests/test_tfx_fg_dxbc.cpp — offline validation of the precompiled TFX
// frame-generation DXBC blobs (src/trt/fsr3_fg/tfx_fg_dxbc_embedded.h).
// The console cannot runtime-compile tfx_fg.hlsl, so these blobs are the
// primary path: every kernel swapchain.cpp asks for must be present and
// parse as a structurally sound cs_5_0 DXBC container. Source freshness
// (fingerprint vs current HLSL) is checked by
// `python3 tools/gen_tfx_fg_dxbc.py --check` in the gate.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../src/trt/fsr3_fg/tfx_fg_dxbc_embedded.h"

static int g_failures = 0;
#define CHECK(cond, msg)                                              \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL: %s\n", msg);                                 \
      ++g_failures;                                                   \
    }                                                                 \
  } while (0)

static uint32_t read_u32(const unsigned char* p) {
  uint32_t v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

static bool validate_dxbc(const tfx_fg_dxbc_entry& e) {
  char msg[160];
  auto fail = [&](const char* why) {
    std::snprintf(msg, sizeof(msg), "%s: %s", e.macro, why);
    CHECK(false, msg);
    return false;
  };
  if (e.len < 32) return fail("blob smaller than DXBC header");
  if (std::memcmp(e.data, "DXBC", 4) != 0) return fail("missing DXBC magic");
  if (read_u32(e.data + 24) != e.len) return fail("size field != blob size");
  const uint32_t chunk_count = read_u32(e.data + 28);
  if (chunk_count == 0 || 32 + 4ull * chunk_count > e.len)
    return fail("bogus chunk count");
  bool saw_shader_chunk = false;
  for (uint32_t i = 0; i < chunk_count; ++i) {
    const uint32_t off = read_u32(e.data + 32 + 4 * i);
    if (off + 8ull > e.len) return fail("chunk offset out of bounds");
    const uint32_t size = read_u32(e.data + off + 4);
    if (off + 8ull + size > e.len) return fail("chunk overruns blob");
    if (std::memcmp(e.data + off, "SHEX", 4) == 0 ||
        std::memcmp(e.data + off, "SHDR", 4) == 0) {
      saw_shader_chunk = true;
      if (size < 4) return fail("shader chunk too small");
      // cs_5_0 version token: program type 5 (compute), SM 5.0.
      if (read_u32(e.data + off + 8) != 0x00050050u)
        return fail("shader chunk is not cs_5_0");
    }
  }
  if (!saw_shader_chunk) return fail("no SHEX/SHDR shader chunk");
  return true;
}

int main() {
  // The exact kernel set swapchain.cpp ensure_d3d11_tfx_fg_pipe() creates.
  static const char* kExpected[] = {
      "TFX_FG_PASS_PREPARE_LUMA",       "TFX_FG_PASS_LUMA_PYRAMID",
      "TFX_FG_PASS_GENERATE_SCD_HISTOGRAM",
      "TFX_FG_PASS_COMPUTE_SCD_DIVERGENCE",
      "TFX_FG_PASS_COMPUTE_OF",         "TFX_FG_PASS_FILTER_OF",
      "TFX_FG_PASS_SCALE_OF",           "TFX_FG_PASS_OF_VECTOR_FIELD",
      "TFX_FG_PASS_FRAME_INTERPOLATION", "TFX_FG_PASS_INPAINTING_PYRAMID",
      "TFX_FG_PASS_INPAINTING",
  };
  constexpr size_t kExpectedCount = sizeof(kExpected) / sizeof(kExpected[0]);
  CHECK(k_tfx_fg_dxbc_kernel_count == kExpectedCount,
        "embedded kernel count != 11");
  CHECK(std::strlen(k_tfx_fg_dxbc_source_fingerprint) == 64,
        "source fingerprint present");
  CHECK(k_tfx_fg_dxbc_compiler[0] != '\0', "compiler provenance recorded");

  size_t total_bytes = 0;
  for (size_t i = 0; i < kExpectedCount; ++i) {
    const tfx_fg_dxbc_entry* found = nullptr;
    for (size_t j = 0; j < k_tfx_fg_dxbc_kernel_count; ++j) {
      if (std::strcmp(k_tfx_fg_dxbc_kernels[j].macro, kExpected[i]) == 0)
        found = &k_tfx_fg_dxbc_kernels[j];
    }
    char msg[160];
    std::snprintf(msg, sizeof(msg), "%s embedded", kExpected[i]);
    CHECK(found != nullptr, msg);
    if (!found) continue;
    // No placeholder/stub blobs: the smallest real kernel is >1 KB.
    std::snprintf(msg, sizeof(msg), "%s blob is real-sized (%zu bytes)",
                  kExpected[i], found->len);
    CHECK(found->len > 1024, msg);
    validate_dxbc(*found);
    total_bytes += found->len;
  }
  // No duplicate macros.
  for (size_t i = 0; i < k_tfx_fg_dxbc_kernel_count; ++i)
    for (size_t j = i + 1; j < k_tfx_fg_dxbc_kernel_count; ++j)
      CHECK(std::strcmp(k_tfx_fg_dxbc_kernels[i].macro,
                        k_tfx_fg_dxbc_kernels[j].macro) != 0,
            "duplicate kernel macro");

  if (g_failures != 0) {
    std::printf("test_tfx_fg_dxbc: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("test_tfx_fg_dxbc: OK (%zu kernels, %zu bytes DXBC, "
              "compiler: %s)\n",
              k_tfx_fg_dxbc_kernel_count, total_bytes,
              k_tfx_fg_dxbc_compiler);
  return 0;
}
