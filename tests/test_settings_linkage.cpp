// tiramisu/tests/test_settings_linkage.cpp
// The trt bridge layer resolves its settings hooks as weak `extern "C"`
// symbols. The getters used to live only in namespace longan (C++ linkage),
// so the linker never matched the bridges' declarations: the hooks stayed
// null and six documented knobs (OS personality, write-watch, pad vibration,
// input deadzone, memory budget, audio buffer) silently reported their
// built-in defaults, whatever the user set.
//
// This test declares the hooks exactly as the bridges do but STRONG: if
// src/host/settings.cpp stops exporting any of them the binary fails to
// link, and if one stops forwarding the stored value the check fails.
#include "../src/host/settings.h"

#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

// ---- the bridge-side contract (same names, same C linkage) ----
extern "C" {
void trt_settings_os(int*, int*, int*);
bool trt_settings_write_watch();
bool trt_settings_pad_vibration();
int trt_settings_input_deadzone(void);
int trt_settings_pad_remap_cfg(trt_pad_remap_cfg* out);
int trt_settings_memory_budget_mb(void);
int trt_settings_deferred_vmem_threshold_mb(void);
int trt_settings_audio_buffer_ms();
int trt_settings_tfx_upscale_int(void);
int trt_settings_tfx_mode_int(void);
int trt_settings_tfx_internal_width_int(void);
int trt_settings_tfx_internal_height_int(void);
int trt_settings_tfx_sharpness_int(void);
int trt_settings_tfx_disable_depth_int(void);
int trt_settings_tfx_disable_hud_int(void);
int trt_settings_tfx_disable_camera_int(void);
int trt_settings_tfx_frame_gen_int(void);
int trt_settings_tfx_profile_fg_int(void);
int trt_settings_tfx_profile_depth_int(void);
const char* trt_settings_tfx_profile_reason_str(void);
int trt_settings_frame_rate_cap_int(void);
int trt_settings_vsync_int(void);
}

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                 \
  do {                                                   \
    if (cond) {                                          \
      ++g_pass;                                          \
      printf("  ok: %s\n", (msg));                       \
    } else {                                             \
      ++g_fail;                                          \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__); \
    }                                                    \
  } while (0)

int main() {
  printf("=== Settings linkage: bridge hooks resolve and forward ===\n");

#ifdef _WIN32
  const std::string root = "./trt_settings_linkage_test";
  _mkdir(root.c_str());
#else
  const std::string root = "/tmp/trt_settings_linkage_test";
  mkdir(root.c_str(), 0755);
#endif

  // The symbols exist (a missing definition is already a link error above).
  CHECK(&trt_settings_os != nullptr, "trt_settings_os is exported with C linkage");
  CHECK(&trt_settings_write_watch != nullptr,
        "trt_settings_write_watch is exported with C linkage");
  CHECK(&trt_settings_pad_vibration != nullptr,
        "trt_settings_pad_vibration is exported with C linkage");
  CHECK(&trt_settings_input_deadzone != nullptr,
        "trt_settings_input_deadzone is exported with C linkage");
  CHECK(&trt_settings_memory_budget_mb != nullptr,
        "trt_settings_memory_budget_mb is exported with C linkage");
  CHECK(&trt_settings_deferred_vmem_threshold_mb != nullptr,
        "trt_settings_deferred_vmem_threshold_mb is exported with C linkage");
  CHECK(&trt_settings_audio_buffer_ms != nullptr,
        "trt_settings_audio_buffer_ms is exported with C linkage");
  CHECK(&trt_settings_tfx_upscale_int != nullptr,
        "trt_settings_tfx_upscale_int is exported with C linkage");
  CHECK(&trt_settings_tfx_mode_int != nullptr,
        "trt_settings_tfx_mode_int is exported with C linkage");
  CHECK(&trt_settings_tfx_internal_width_int != nullptr,
        "trt_settings_tfx_internal_width_int is exported with C linkage");
  CHECK(&trt_settings_tfx_internal_height_int != nullptr,
        "trt_settings_tfx_internal_height_int is exported with C linkage");
  CHECK(&trt_settings_tfx_sharpness_int != nullptr,
        "trt_settings_tfx_sharpness_int is exported with C linkage");
  CHECK(&trt_settings_tfx_disable_depth_int != nullptr,
        "trt_settings_tfx_disable_depth_int is exported with C linkage");
  CHECK(&trt_settings_tfx_disable_hud_int != nullptr,
        "trt_settings_tfx_disable_hud_int is exported with C linkage");
  CHECK(&trt_settings_tfx_disable_camera_int != nullptr,
        "trt_settings_tfx_disable_camera_int is exported with C linkage");
  CHECK(&trt_settings_tfx_frame_gen_int != nullptr,
        "trt_settings_tfx_frame_gen_int is exported with C linkage");
  CHECK(&trt_settings_tfx_profile_fg_int != nullptr,
        "trt_settings_tfx_profile_fg_int is exported with C linkage");
  CHECK(&trt_settings_tfx_profile_depth_int != nullptr,
        "trt_settings_tfx_profile_depth_int is exported with C linkage");
  CHECK(&trt_settings_tfx_profile_reason_str != nullptr,
        "trt_settings_tfx_profile_reason_str is exported with C linkage");
  CHECK(&trt_settings_frame_rate_cap_int != nullptr,
        "trt_settings_frame_rate_cap_int is exported with C linkage");
  CHECK(&trt_settings_vsync_int != nullptr,
        "trt_settings_vsync_int is exported with C linkage");

  // Store values that differ from every built-in default, then read them
  // back through the bridge-side hooks.
  longan::host_settings s;
  s.os_major = 10;
  s.os_minor = 0;
  s.os_build = 22621;
  s.win11_personality = false;
  s.write_watch = false;
  s.pad_vibration = false;
  s.input_deadzone = 25;
  s.memory_budget_mb = 3072;
  s.deferred_vmem_threshold_mb = 32;
  s.audio_buffer_ms = 30;
  s.tfx_upscale = true;
  s.tfx_mode = "fsr1";
  s.tfx_internal_width = 1600;
  s.tfx_internal_height = 900;
  s.tfx_sharpness = 65;
  s.tfx_disable_depth = true;
  s.tfx_disable_hud = true;
  CHECK(trt_settings_tfx_frame_gen_int() == 0,
        "tfx_frame_gen defaults to off (0) before store");
  s.tfx_disable_camera = true;
  s.tfx_frame_gen = "auto";
  s.frame_rate_cap = 30;
  s.pad_remap = "a=b";
  s.pad_invert_ry = true;
  s.pad_deadzone = 20;
  s.vsync = false;
  longan::settings_store(s, root);

  int mj = 0, mn = 0, bd = 0;
  trt_settings_os(&mj, &mn, &bd);
  CHECK(mj == 10 && mn == 0 && bd == 22621,
        "trt_settings_os forwards the stored OS personality (22621)");

  CHECK(trt_settings_write_watch() == false,
        "write_watch=false reaches the GetWriteWatch bridge");
  CHECK(trt_settings_pad_vibration() == false,
        "pad_vibration=false reaches the rumble bridge");
  CHECK(trt_settings_input_deadzone() == 25,
        "input_deadzone=25 reaches the input bridge");
  trt_pad_remap_cfg remap_cfg{};
  CHECK(trt_settings_pad_remap_cfg(&remap_cfg) == 1 &&
            remap_cfg.button_map[12] == 0x2000 && remap_cfg.invert_ry &&
            remap_cfg.deadzone_pct == 20,
        "pad remap profile reaches the input bridge");
  CHECK(trt_settings_pad_remap_cfg(nullptr) == 0,
        "pad remap hook rejects a null out pointer");
  CHECK(trt_settings_memory_budget_mb() == 3072,
        "memory_budget_mb=3072 reaches the msvcrt allocator");
  CHECK(trt_settings_deferred_vmem_threshold_mb() == 32,
        "deferred_vmem_threshold_mb=32 reaches the virtual memory pager");
  CHECK(trt_settings_audio_buffer_ms() == 30,
        "audio_buffer_ms=30 reaches the WASAPI bridge");
  CHECK(trt_settings_tfx_upscale_int() == 1,
        "tfx_upscale=true reaches the D3D bridge");
  CHECK(trt_settings_tfx_mode_int() == 1,
        "tfx_mode=fsr1 reaches the D3D bridge as code 1");
  CHECK(trt_settings_tfx_internal_width_int() == 1600 &&
            trt_settings_tfx_internal_height_int() == 900,
        "tfx_internal_width/height reach the D3D bridge");
  CHECK(trt_settings_tfx_sharpness_int() == 65,
        "tfx_sharpness=65 reaches the D3D bridge");
  CHECK(trt_settings_tfx_disable_depth_int() == 1 &&
            trt_settings_tfx_disable_hud_int() == 1 &&
            trt_settings_tfx_disable_camera_int() == 1,
        "tfx_disable_depth/hud/camera=true reach the D3D bridge");
  CHECK(trt_settings_tfx_frame_gen_int() == 1,
        "tfx_frame_gen=auto reaches the D3D bridge as code 1");
  s.tfx_frame_gen = "on";
  longan::settings_store(s, root);
  CHECK(trt_settings_tfx_frame_gen_int() == 2,
        "tfx_frame_gen=on reaches the D3D bridge as code 2");
  longan::settings_set_game_needs_tfx(
      true, "fsr1", 1280, 720, true, "depth", "30fps-locked with depth buffer");
  CHECK(trt_settings_tfx_profile_fg_int() == 1 &&
            trt_settings_tfx_profile_depth_int() == 1 &&
            std::string(trt_settings_tfx_profile_reason_str()) ==
                "30fps-locked with depth buffer",
        "TFX profile FG enabled/depth/reason reach D3D bridge C getters");
  longan::settings_set_game_needs_tfx(false, "auto", 1280, 720);
  CHECK(trt_settings_frame_rate_cap_int() == 30 && trt_settings_vsync_int() == 0,
        "frame_rate_cap=30 and vsync=0 reach the D3D bridge");

  // win11_personality still floors the reported build at 22000 even when the
  // stored build is lower — the same rule the dashboard promises.
  s.os_build = 19045;
  s.win11_personality = true;
  longan::settings_store(s, root);
  mj = mn = bd = 0;
  trt_settings_os(&mj, &mn, &bd);
  CHECK(bd >= 22000, "win11_personality floors the reported build at 22000");

  printf("%d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
