// tiramisu/src/host/launch_verdict_scan.cpp
// The pre-first-launch verdict scan (see launch_verdict.h).
//
// Split from launch_verdict.cpp because this half links the synthesizer and
// the host capability probes; the read/mapping half stays dependency-light
// for the dashboard and its offline test.
//
// The scan reads only what the existing library scan and launch already
// read: the selected title's PE metadata and import tables, via
// trt_synthesize_engine, then the catalog-based preflight. It never
// provisions or registers bridges, so it cannot race the launch path's
// provisioning the way an on-selection synthesize+provision could; it runs
// inside the library scan, next to the synthesize that was already there.
#include "launch_verdict.h"

#include "../trt/bridge_d3d.h"
#include "../trt/bridge_opengl32.h"
#include "../trt/engine_synthesizer.h"
#include "../trt/mono_host.h"
#include "update_check.h"

namespace longan {

trt_host_caps launch_verdict_host_caps() {
  // The same probes, in the same words, as the launch path in main.cpp.
  trt_host_caps caps{};
  caps.d3d11_device = trt_gpu_host_device_present();
  caps.d3d12_device = trt_gpu_host_d3d12_present();
  caps.compositor = trt_gpu_host_swapchain_present();
  caps.opengl_renderer = trt_gl_render_hooks_present();
  caps.mono_host = trt_mono_host_present();
  // The console host always has an audio endpoint (WASAPI/XAudio2 are
  // registered before any library scan); the offline harness passes its own
  // caps to the scan instead of calling this.
  caps.audio_device = 1;
  return caps;
}

bool launch_verdict_scan_profile(const trt_engine_profile& prof,
                                 const trt_host_caps& caps,
                                 launch_verdict* out) {
  if (out) *out = {};
  if (!out || !launch_verdict_scan_caps_ready(caps)) return false;
  // Stamp the verdict with the running build so a later Tiramisu release
  // expires it and the shelf rescans (launch_verdict_stamp_current).
  trt_preflight_set_build_version(update_current_version().c_str());
  trt_preflight_report report{};
  trt_engine_launch_preflight(&prof, &caps, &report);
  // The preflight stored the verdict in profile.json; read it back through
  // the same reader the shelf uses, so scan and shelf can never disagree
  // about what was stored.
  const std::string& root = prof.report_dir.empty() ? prof.game_dir : prof.report_dir;
  return launch_verdict_read(root, out);
}

bool launch_verdict_scan(const std::string& game_dir,
                         const std::string& exe_hint,
                         const trt_host_caps& caps, launch_verdict* out) {
  if (out) *out = {};
  if (!out || game_dir.empty() || !launch_verdict_scan_caps_ready(caps))
    return false;
  trt_engine_profile prof;
  if (!trt_synthesize_engine(game_dir.c_str(),
                             exe_hint.empty() ? nullptr : exe_hint.c_str(),
                             &prof))
    return false;
  return launch_verdict_scan_profile(prof, caps, out);
}

}  // namespace longan
