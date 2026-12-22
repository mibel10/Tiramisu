// tiramisu/src/trt/telemetry_present.h
// Present-backend ids for telemetry render completeness (Slice 4,
// 2026-12-22). One real guest present reaches record_present() in
// bridge_d3d.cpp exactly once, tagged with the guest graphics API that
// produced it -- not the host API it was translated onto (D3D9/D3D8/
// DDraw/Vulkan/GL all present the host D3D11 swapchain, so tagging at
// the host Present would mislabel every one of them d3d11 and, if the
// guest entry point also counted, double-count).
//
// Layering (verified in code 2026-12-22):
//   DXGI Present/Present1 (D3D11, D3D10 via the DXGI proxy, D3D12 when
//     g_sc_is_d3d12) -> record_present in bridge_d3d.cpp directly.
//   FNA3D D3D11 driver SwapBuffers -> trt_telemetry_note_present (host-
//     adopted D3D11 chain; counted in the d3d11 bucket, signature kept
//     for the external FNA3D driver).
//   D3D9 Present/PresentEx, D3D8 Present (device + additional swapchain)
//     and DDraw Flip / primary-surface Unlock all layer onto the SAME
//     d3d9_hooks.present host hook. D3D8/DDraw tag the pending source
//     (trt_telemetry_present_source) around the synchronous hook call;
//     the host backend takes it (trt_telemetry_take_present_source,
//     default d3d9) and reports the real host Present result via
//     trt_telemetry_note_present_backend. Counting only there means a
//     guest Present with no host backend bound (fake D3D_OK, nothing on
//     screen) is never counted.
//   Vulkan vkQueuePresentKHR -> vk hooks.present -> host backend
//     Present -> note backend vk. A present with no swapchain/hooks
//     never reaches the host and is not counted.
//   OpenGL wglSwapBuffers/wglSwapLayerBuffers and GDI32 SwapBuffers ->
//     trt_wgl_swap_buffers -> GL hooks.swap_buffers -> host backend
//     Present -> note backend gl. No GL hooks bound = nothing presented,
//     not counted.
//   GDI BitBlt/StretchBlt/SetDIBitsToDevice to a window DC: PARKED, not
//     counted. The GDI raster (gdi_raster.h) is per-DC and explicitly
//     not a compositor; no host path uploads a window DC to the
//     swapchain, so those pixels never reach the screen and counting
//     them would fabricate presents. presents_gdi stays reserved and
//     unemitted (absent = not measured) until a GDI compositor exists.
//   Dashboard/menu swapchain_present() is host UI, never counted.
//   Frame-gen generated presents are tagged generated at the TFX call
//     site: they feed the perf frame-time histogram (presented cadence)
//     and presents_generated, never the real counters or the funnel.
#ifndef TIRAMISU_TELEMETRY_PRESENT_H
#define TIRAMISU_TELEMETRY_PRESENT_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

enum trt_present_backend {
  TRT_PRESENT_D3D11 = 0,  // incl. D3D10 (DXGI proxy) + FNA host-adopted
  TRT_PRESENT_D3D12 = 1,
  TRT_PRESENT_D3D9 = 2,
  TRT_PRESENT_D3D8 = 3,
  TRT_PRESENT_DDRAW = 4,
  TRT_PRESENT_VK = 5,
  TRT_PRESENT_GL = 6,
  TRT_PRESENT_BACKEND_COUNT = 7,
};

// One completed host present for a guest frame. hr is the host Present
// result; only hr == 0 counts. w/h = swapchain size at present time as
// known at that path (0 = unknown, keeps the previous resolution).
void trt_telemetry_note_present_backend(int backend, int hr, u32 w, u32 h);
// Legacy FNA entry point: a real present on the host-adopted D3D11 chain.
void trt_telemetry_note_present(int hr);
// Tag the guest API behind the next synchronous d3d9_hooks.present call
// (D3D8/DDraw layering); backend < 0 clears. Callers clear after the
// hook returns so a hook that never consumes it cannot leak the tag
// into an unrelated later present.
void trt_telemetry_present_source(int backend);
// Host d3d9 backend: consume the pending source tag (default D3D9).
int trt_telemetry_take_present_source(void);
// Total REAL successful guest presents across all backends (generated
// frame-gen presents excluded). This is telemetry `presents`.
u64 trt_telemetry_presents(void);
// Per-backend real presents + generated + last present resolution.
// out_by_backend has TRT_PRESENT_BACKEND_COUNT entries; any out
// pointer may be NULL.
void trt_telemetry_present_breakdown(u64* out_by_backend, u64* out_generated,
                                     u32* out_res_w, u32* out_res_h);

#ifdef __cplusplus
}
#endif

#endif
