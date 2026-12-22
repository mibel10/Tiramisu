// tiramisu/tests/test_telemetry.cpp
// Offline checks for opt-in anonymous crash/launch telemetry:
//   - endpoint assembly
//   - hard privacy gate (crash_report=false writes nothing and purges queue)
//   - random UUID v4 anon_id generation & persistence
//   - missing-API census parsing, distinct counts, and 64-name cap
//   - crash & launch JSON v3 shape + 16KB record cap & truncation order
//   - exact console model mapping (one, one_s, one_x, series_s, series_x, unknown)
//   - settings snapshot shape, 512-char cap, and path/name/UI exclusions
//   - crash backtrace format/16-frame cap (crash-only) + session facts
//   - 50-file queue cap (drop oldest) & 20-upload batch + stop-on-failure
//   - host_settings telemetry_prompt_done & dashboard_settings_json round-trip
#include "../src/host/telemetry.h"
#include "../src/host/settings.h"
#include "../src/trt/trt.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

extern "C" void trt_video_set_app_mem_mb(uint64_t mb);
extern "C" void trt_telemetry_note_present_backend(int backend, int hr,
                                                   uint32_t w, uint32_t h);
extern "C" void trt_gpu_reset_render_stats(void);
extern "C" void* TRT_STDCALL trt_GetProcAddress(void* handle, const char* name);
extern "C" void* trt_thunk_make(const trt_backend* be, const char* kind,
                                const char* mod, const char* sym);

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, what)                                            \
  do {                                                               \
    ++g_checks;                                                      \
    if (cond) {                                                      \
      printf("PASS %s\n", what);                                     \
    } else {                                                         \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);         \
      ++g_failures;                                                  \
    }                                                                \
  } while (0)

static std::string slurp(const std::string& path) {
  std::string out;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  fclose(f);
  return out;
}

static bool looks_like_uuid_v4(const std::string& u) {
  if (u.size() != 36) return false;
  for (size_t i = 0; i < u.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (u[i] != '-') return false;
    } else {
      const char c = u[i];
      const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      if (!hex) return false;
    }
  }
  if (u[14] != '4') return false;
  if (u[19] != '8' && u[19] != '9' && u[19] != 'a' && u[19] != 'b') return false;
  return true;
}

static std::string extract_json_string_field(const std::string& json, const char* key) {
  const std::string pat = std::string("\"") + key + "\":\"";
  const size_t pos = json.find(pat);
  if (pos == std::string::npos) return {};
  size_t i = pos + pat.size();
  std::string out;
  while (i < json.size() && json[i] != '"') {
    if (json[i] == '\\' && i + 1 < json.size()) ++i;
    out.push_back(json[i++]);
  }
  return out;
}

int main() {
  char root_tmpl[] = "/tmp/tstelem_test_XXXXXX";
  CHECK(mkdtemp(root_tmpl) != nullptr, "temp LocalState created");
  const std::string local_state = root_tmpl;

  // 1. Endpoint assembly
  {
    const std::string ep = longan::telemetry_endpoint_url();
    CHECK(ep.rfind("https://zynema.org/x/", 0) == 0 && ep.size() == 45,
          "endpoint URL assembled");
  }

  // 2. Hard privacy gate when opted_in == false
  {
    CHECK(longan::telemetry_get_or_create_anon_id(local_state, false).empty(),
          "anon_id not generated when opted out");
    CHECK(slurp(longan::telemetry_anon_id_path(local_state)).empty(),
          "anon_id.txt does not exist when opted out");

    longan::telemetry_crash_input ci;
    ci.game = "DemoGame";
    ci.exe = "demo.exe";
    ci.fault_code = 0xc0000005u;
    ci.fault_module = "[GUEST] demo.exe";
    ci.fault_offset = "0x1234";
    CHECK(!longan::telemetry_record_crash(local_state, false, ci),
          "crash record refused when opted out");

    longan::telemetry_launch_input li;
    li.game = "DemoGame";
    li.exe = "demo.exe";
    li.phase = longan::launch_phase::native_entry;
    li.outcome = longan::launch_outcome::guest_exit;
    li.code = 0;
    CHECK(!longan::telemetry_record_launch(local_state, false, li),
          "launch record refused when opted out");
    CHECK(longan::telemetry_queue_count(local_state) == 0,
          "queue stays empty when opted out");
  }

  // 2b. Funnel: no session begun => old schema, no funnel keys at all
  // (absence = not measured; must not read as measured-zero).
  {
    longan::telemetry_launch_input li;
    li.game = "NoSessionGame";
    li.exe = "nosession.exe";
    li.phase = longan::launch_phase::none;
    li.outcome = longan::launch_outcome::host_abort;
    li.code = 1;
    CHECK(longan::telemetry_record_launch(local_state, true, li),
          "funnel: no-session launch queued");
    const auto files = longan::telemetry_queue_files(local_state);
    const std::string json = files.empty() ? "" : slurp(files.back());
    CHECK(json.find("funnel_stage") == std::string::npos &&
              json.find("input_count") == std::string::npos &&
              json.find("audio_started") == std::string::npos &&
              json.find("save_count") == std::string::npos &&
              json.find("\"hung\"") == std::string::npos &&
              json.find("no_progress_secs") == std::string::npos &&
              json.find("heartbeat_stale_secs") == std::string::npos,
          "funnel: no-session record carries no funnel/heartbeat keys");
    longan::telemetry_purge_queue(local_state);
  }

  // 3. Random UUID v4 anon_id persistence
  const std::string uuid1 = longan::telemetry_get_or_create_anon_id(local_state, true);
  const std::string uuid2 = longan::telemetry_get_or_create_anon_id(local_state, true);
  CHECK(looks_like_uuid_v4(uuid1), "anon_id is a valid UUID v4");
  CHECK(uuid1 == uuid2, "anon_id persists across calls");

  {
    longan::feedback_input input;
    input.message = "Please add \"favorites\".";
    input.game = "Z:\\private\\Game";
    input.launch_id = uuid1;
    input.launch_result = "Code 0x0000007f";
    const auto feature = longan::telemetry_feedback_json(input, uuid2, "0.2.39.0", "series_s");
    CHECK(feature.find("\\\"favorites\\\"") != std::string::npos &&
          feature.find("\"category\":\"feature\"") != std::string::npos &&
          feature.find("launch_id") == std::string::npos && feature.find("anon_id") == std::string::npos,
          "manual feature feedback escapes text and omits game and automatic telemetry identifiers");
    input.kind = longan::feedback_kind::bug;
    const auto bug = longan::telemetry_feedback_json(input, uuid2, "0.2.39.0", "series_s");
    CHECK(bug.find("\"game\":\"Game\"") != std::string::npos &&
          bug.find("private") == std::string::npos && bug.find("\"launch_id\"") != std::string::npos,
          "bug feedback includes only the reviewed game basename and the optional report reference");
    input.message = " \t\n";
    CHECK(longan::telemetry_feedback_json(input, uuid2, "0.2.39.0", "series_s").empty(),
          "blank feedback is rejected");
    input.message.assign(longan::k_feedback_max_characters + 1, 'a');
    CHECK(longan::telemetry_feedback_json(input, uuid2, "0.2.39.0", "series_s").empty(),
          "over-limit feedback is rejected");
  }

  // 4. Missing-API census + 64-entry cap + frequency ordering
  {
    longan::telemetry_begin_session("C:\\games\\MyGame", "Binaries\\Win64\\MyGame.exe");
    CHECK(longan::telemetry_session_report_id().empty(), "opted-out session has no report reference");
    CHECK(longan::telemetry_session_game() == "MyGame", "session game leaf extracted");
    CHECK(longan::telemetry_session_exe() == "MyGame.exe", "session exe leaf extracted");
    CHECK(longan::telemetry_session_launches() == 1, "session_launches increments");

    longan::telemetry_observe_log("[tid=1] unrelated log line");
    longan::telemetry_observe_log(
        "[tid=2] trt: STUB advapi32.dll!RegOpenKeyExW called (unimplemented) -> ret=0x0");
    longan::telemetry_observe_log(
        "[tid=2] trt: STUB advapi32.dll!RegOpenKeyExW called (unimplemented) -> ret=0x0");
    longan::telemetry_observe_log(
        "[tid=3] d3d9: device slot 9 (GetCreationParameters) called (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=3] d3d8: device slot 41 (GetViewport) called (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=4] d3d12: ID3D12Device5::CreateStateObject -> E_NOTIMPL (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=5] dsound: DuplicateSoundBuffer (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=5] xaudio2: xv_GetEffectParameters called (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=5] dsound: dsb_SetFX called (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=5] winmm: midiInOpen called (unimplemented)");

    const auto initial_apis = longan::telemetry_session_missing_apis();
    bool saw_d3d8 = false, saw_d3d9 = false, saw_d3d12 = false, saw_dsound = false;
    bool saw_xa2 = false, saw_dsfx = false, saw_midi_in = false;
    for (const auto& hit : initial_apis) {
      if (hit.name == "d3d8:GetViewport") saw_d3d8 = true;
      if (hit.name == "d3d9:GetCreationParameters") saw_d3d9 = true;
      if (hit.name == "ID3D12Device5::CreateStateObject") saw_d3d12 = true;
      if (hit.name == "dsound:DuplicateSoundBuffer") saw_dsound = true;
      if (hit.name == "xaudio2:xv_GetEffectParameters") saw_xa2 = true;
      if (hit.name == "dsound:dsb_SetFX") saw_dsfx = true;
      if (hit.name == "winmm:midiInOpen") saw_midi_in = true;
    }
    CHECK(saw_d3d8 && saw_d3d9 && saw_d3d12 && saw_dsound &&
              saw_xa2 && saw_dsfx && saw_midi_in,
          "census captures d3d8, d3d9, d3d12, dsound, xaudio2, and winmm unimplemented hits");

    for (int i = 0; i < 70; ++i) {
      char buf[160];
      snprintf(buf, sizeof(buf),
               "[tid=9] d3d9: device slot %d (Api_%02d) called (unimplemented)",
               i, i);
      longan::telemetry_observe_log(buf);
    }

    const auto apis = longan::telemetry_session_missing_apis();
    CHECK(apis.size() == 64, "missing_apis census capped at 64");
    CHECK(!apis.empty() && apis[0].name == "advapi32.dll!RegOpenKeyExW" && apis[0].count == 2,
          "most frequent missing API ranked first with count");
  }

  // 5. Crash & launch record JSON v3 shape, session facts, and crash-only backtrace
  {
    trt_video_set_app_mem_mb(1536);
    longan::telemetry_begin_session("CoolGame", "cool.exe");
    longan::telemetry_set_session_engine("Unity (IL2CPP)");
    longan::telemetry_observe_log(
        "[tid=1] d3d9: device slot 118 (CreateQuery) called (unimplemented)");

    longan::telemetry_crash_input ci;
    ci.fault_code = 0xc0000005u;
    ci.fault_module = "[GUEST] GameAssembly.dll";
    ci.fault_offset = "0x1a2b3";
    ci.app_version = "0.2.6.1";
    ci.phase = longan::launch_phase::native_entry;
    ci.console_family = "series_x";
    ci.os_build = 26100;
    ci.session_secs = 19;
    ci.ts = 1796242927;
    ci.backtrace.push_back("C:\\Games\\CoolGame\\GameAssembly.dll+0x1a2b3");
    ci.backtrace.push_back("UnityPlayer.dll+0x4400");
    for (int f = 2; f < 20; ++f) {
      ci.backtrace.push_back("frame_" + std::to_string(f) + ".dll+0x100");
    }
    CHECK(longan::telemetry_record_crash(local_state, true, ci), "crash record queued");

    longan::telemetry_launch_input li;
    li.phase = longan::launch_phase::native_entry;
    li.outcome = longan::launch_outcome::guest_exit;
    li.code = 42;
    li.app_version = "0.2.6.1";
    li.console_family = "series_s";
    li.os_build = 26100;
    li.ts = 1796242928;
    CHECK(longan::telemetry_record_launch(local_state, true, li), "launch record queued");

    const auto files = longan::telemetry_queue_files(local_state);
    CHECK(files.size() == 2, "two records queued");
    const std::string crash_json = slurp(files[0]);
    const std::string launch_json = slurp(files[1]);
    CHECK(crash_json.find("\"v\":3") != std::string::npos &&
              crash_json.find("\"kind\":\"crash\"") != std::string::npos &&
              crash_json.find("\"anon_id\":\"" + uuid1 + "\"") != std::string::npos &&
              crash_json.find("\"console\":\"series_x\"") != std::string::npos &&
              crash_json.find("\"os_build\":26100") != std::string::npos &&
              crash_json.find("\"game\":\"CoolGame\"") != std::string::npos &&
              crash_json.find("\"exe\":\"cool.exe\"") != std::string::npos &&
              crash_json.find("\"engine\":\"Unity (IL2CPP)\"") != std::string::npos &&
              crash_json.find("\"session_secs\":19") != std::string::npos &&
              crash_json.find("\"app_mem_mb\":1536") != std::string::npos &&
              crash_json.find("\"settings\":\"default_input=") != std::string::npos &&
              crash_json.find("\"fault_code\":\"0xc0000005\"") != std::string::npos &&
              crash_json.find("\"fault_module\":\"[GUEST] GameAssembly.dll\"") != std::string::npos &&
              crash_json.find("\"phase\":\"native_entry\"") != std::string::npos &&
              crash_json.find("\"fault_offset\":\"0x1a2b3\"") != std::string::npos &&
              crash_json.find("\"missing_apis\":[\"d3d9:CreateQuery\"]") != std::string::npos &&
              crash_json.find("\"missing_imports\":[") != std::string::npos &&
              crash_json.find("\"failed_loads\":[") != std::string::npos &&
              crash_json.find("\"gfx_errors\":[") != std::string::npos &&
              crash_json.find("\"backtrace\":[\"GameAssembly.dll+0x1a2b3\",\"UnityPlayer.dll+0x4400\"") != std::string::npos &&
              crash_json.find("frame_15.dll+0x100") != std::string::npos &&
              crash_json.find("frame_16.dll+0x100") == std::string::npos &&
              crash_json.find("C:\\\\Games") == std::string::npos &&
              crash_json.find("\"session_launches\":2") != std::string::npos &&
              crash_json.find("\"ts\":1796242927") != std::string::npos,
          "crash JSON carries all expected v3 fields, session facts, and 16-frame sanitized backtrace");
    CHECK(launch_json.find("\"v\":3") != std::string::npos &&
              launch_json.find("\"kind\":\"launch\"") != std::string::npos &&
              launch_json.find("\"engine\":\"Unity (IL2CPP)\"") != std::string::npos &&
              launch_json.find("\"session_secs\":0") != std::string::npos &&
              launch_json.find("\"app_mem_mb\":1536") != std::string::npos &&
              launch_json.find("\"settings\":\"default_input=") != std::string::npos &&
              launch_json.find("\"phase\":\"native_entry\"") != std::string::npos &&
              launch_json.find("\"outcome\":\"guest_exit\"") != std::string::npos &&
              launch_json.find("\"code\":42") != std::string::npos &&
              launch_json.find("\"console\":\"series_s\"") != std::string::npos &&
              launch_json.find("\"missing_apis\":[\"d3d9:CreateQuery\"]") != std::string::npos &&
              launch_json.find("\"missing_imports\":[") != std::string::npos &&
              launch_json.find("\"failed_loads\":[") != std::string::npos &&
              launch_json.find("\"gfx_errors\":[") != std::string::npos &&
              launch_json.find("\"backtrace\"") == std::string::npos,
          "launch JSON carries all expected v3 fields and omits backtrace");

    // Opt-out purge deletes previously queued records!
    CHECK(longan::telemetry_record_launch(local_state, false, li) == false,
          "recording while opted out returns false");
    CHECK(longan::telemetry_queue_count(local_state) == 0,
          "opt-out hard gate purges previously queued records");
    trt_video_set_app_mem_mb(0);
  }

  // 5b. Loader import gaps (NAMED GAP / SYNTH / FAIL IMPORT / DELAY / GetProcAddress),
  //     failed_loads, gfx_errors dedup/counting, and caps (48/16/24)
  {
    longan::telemetry_begin_session("RichFailGame", "rich.exe");
    longan::telemetry_observe_log(
        "trt: PE32 import ddraw.dll!DirectDrawCreate is a NAMED GAP (bound to a 0-returning stub)");
    longan::telemetry_observe_log(
        "trt: PE32 import ddraw.dll!DirectDrawCreate is a NAMED GAP (bound to a 0-returning stub)");
    longan::telemetry_observe_log(
        "trt: PE32 DELAY import ole32.dll!CoCreateInstanceEx is a NAMED GAP (stubbed)");
    longan::telemetry_observe_log(
        "[tid=2] x86: GetProcAddress(winmm.dll!timeBeginPeriod) -> 0 (NAMED GAP: no bridge for this symbol)");
    longan::telemetry_observe_log(
        "[tid=3] trt: [HONEST-FAIL] unresolved import foo.dll!BarFunc -> honest-fail thunk (ret=0x0)");
    longan::telemetry_observe_log(
        "trt: FAIL IMPORT (unresolvable symbol): baz.dll!MissingFn");
    longan::telemetry_observe_log(
        "trt: FAIL IMPORT (unresolvable symbol): import dir out of image");
    longan::telemetry_observe_log(
        "[tid=4] trt: DELAY d3dcompiler_47.dll!D3DCompile -> fail-visible thunk (default ret=0x0)");
    longan::telemetry_observe_log(
        "[tid=4] trt: unresolved cyclic DLL import: cyc.dll!Init");
    longan::telemetry_observe_log(
        "[tid=5] kernel32: GetProcAddress(kernel32.dll!OptApi) -> NULL");
    // 2b: x86 unknown-module handle (Bendy): recorded as
    // handle-0xXXXXXXXX!symbol, not swallowed.
    longan::telemetry_observe_log(
        "[tid=6] x86: GetProcAddress(handle 0x00001000, \"?SomeFunc@Foo@@QAEXXZ\") -> 0 (unknown module)");
    // R1: anti-cheat module bound honest-fail is named NOT SUPPORTED.
    longan::telemetry_observe_log(
        "trt: [HONEST-FAIL] unresolved import EasyAntiCheat_x64.dll!CreateGameClient -> honest-fail thunk (ret=0x0) NOT SUPPORTED (anti-cheat/DRM module)");

    const auto imps = longan::telemetry_session_missing_imports();
    CHECK(imps.size() == 10 &&
              imps[0] == "ddraw.dll!DirectDrawCreate" &&
              imps[1] == "ole32.dll!CoCreateInstanceEx" &&
              imps[2] == "winmm.dll!timeBeginPeriod" &&
              imps[3] == "foo.dll!BarFunc" &&
              imps[4] == "baz.dll!MissingFn" &&
              imps[5] == "d3dcompiler_47.dll!D3DCompile" &&
              imps[6] == "cyc.dll!Init" &&
              imps[7] == "kernel32.dll!OptApi" &&
              imps[8] == "handle-0x00001000!?SomeFunc@Foo@@QAEXXZ" &&
              imps[9] == "EasyAntiCheat_x64.dll!CreateGameClient",
          "missing_imports parses and dedups NAMED GAP, HONEST-FAIL, FAIL IMPORT, DELAY, cyclic, GetProcAddress, unknown-module handle, and anti-cheat NOT SUPPORTED");
    {
      const auto evs = longan::telemetry_session_last_events(64);
      bool has_honestfail = false, has_imp = false, has_notsupported = false;
      for (const auto& e : evs) {
        if (e == "honestfail:foo.dll!BarFunc") has_honestfail = true;
        if (e == "imp:foo.dll!BarFunc") has_imp = true;
        if (e == "notsupported:anticheat-drm:EasyAntiCheat_x64.dll")
          has_notsupported = true;
      }
      CHECK(has_honestfail && has_imp && has_notsupported,
            "last_events carries honestfail:/imp: mod!sym and notsupported:anticheat-drm:module");
    }

    longan::telemetry_observe_log("[tid=1] trt: cannot read C:\\Games\\Demo\\physx.dll");
    longan::telemetry_observe_log("[tid=1] trt: cannot read /tmp/Demo/physx.dll");
    longan::telemetry_observe_log(
        "[tid=1] trt: guest image broken.dll failed to map (IMPORT (unresolvable symbol))");
    longan::telemetry_observe_log(
        "[tid=2] modtrace: LoadLibraryW -> \"D:\\Bin\\steam_api_ext.dll\" handle=NULL");
    longan::telemetry_observe_log(
        "[tid=2] modtrace: LoadLibraryExW -> \"nvngx_dlss.dll\" flags=0x0 handle=NULL");
    longan::telemetry_observe_log(
        "[tid=2] modtrace: LoadLibraryW -> \"ok.dll\" handle=0x1234");
    longan::telemetry_observe_log(
        "[tid=2] modtrace: LoadLibraryW -> \"(null)\" handle=NULL");
    longan::telemetry_observe_log(
        "[tid=2] x86: LoadLibrary(\"legacy32.dll\") -> handle 0x00000000 (32-bit dynamic)");

    const auto loads = longan::telemetry_session_failed_loads();
    CHECK(loads.size() == 5 &&
              loads[0] == "physx.dll" &&
              loads[1] == "broken.dll" &&
              loads[2] == "steam_api_ext.dll" &&
              loads[3] == "nvngx_dlss.dll" &&
              loads[4] == "legacy32.dll",
          "failed_loads parses and dedups DLL load failures");

    trt_telemetry_gfx_error("device_removed=0x887A0005");
    trt_telemetry_gfx_error("device_removed=0x887A0005");
    trt_telemetry_gfx_error("d3d11_createdevice=0x887A0004");
    for (int i = 0; i < 7; ++i) trt_telemetry_gfx_shader_fail();
    const auto gfx = longan::telemetry_session_gfx_errors();
    CHECK(gfx.size() == 3 &&
              gfx[0] == "device_removed=0x887A0005" &&
              gfx[1] == "d3d11_createdevice=0x887A0004" &&
              gfx[2] == "shader_fail x7",
          "gfx_errors dedups device_removed/createdevice and counts shader_fail x7");

    longan::telemetry_crash_input rci;
    rci.fault_code = 0xc0000005u;
    rci.fault_module = "[GUEST] rich.exe";
    rci.fault_offset = "0x10";
    rci.ts = 1796242930;
    CHECK(longan::telemetry_record_crash(local_state, true, rci),
          "rich crash record queued");
    longan::telemetry_launch_input rli;
    rli.phase = longan::launch_phase::native_entry;
    rli.outcome = longan::launch_outcome::guest_fault;
    rli.code = 0xc0000005u;
    rli.ts = 1796242931;
    CHECK(longan::telemetry_record_launch(local_state, true, rli),
          "rich launch record queued");

    const auto rfiles = longan::telemetry_queue_files(local_state);
    CHECK(rfiles.size() == 2, "two rich records queued");
    const std::string rcrash = slurp(rfiles[0]);
    const std::string rlaunch = slurp(rfiles[1]);
    CHECK(rcrash.find("\"missing_imports\":[\"ddraw.dll!DirectDrawCreate\"") != std::string::npos &&
              rcrash.find("\"failed_loads\":[\"physx.dll\"") != std::string::npos &&
              rcrash.find("\"gfx_errors\":[\"device_removed=0x887A0005\",\"d3d11_createdevice=0x887A0004\",\"shader_fail x7\"]") != std::string::npos &&
              rlaunch.find("\"missing_imports\":[\"ddraw.dll!DirectDrawCreate\"") != std::string::npos &&
              rlaunch.find("\"failed_loads\":[\"physx.dll\"") != std::string::npos &&
              rlaunch.find("\"gfx_errors\":[\"device_removed=0x887A0005\",\"d3d11_createdevice=0x887A0004\",\"shader_fail x7\"]") != std::string::npos,
          "both crash and launch records carry missing_imports, failed_loads, and gfx_errors");
    longan::telemetry_purge_queue(local_state);

    // Caps: 48 missing_imports, 16 failed_loads, 24 gfx_errors
    longan::telemetry_begin_session("CapGame", "cap.exe");
    for (int i = 0; i < 60; ++i) {
      longan::telemetry_record_missing_import("m.dll!Fn_" + std::to_string(i));
    }
    for (int i = 0; i < 25; ++i) {
      longan::telemetry_record_failed_load("lib_" + std::to_string(i) + ".dll");
    }
    for (int i = 0; i < 30; ++i) {
      char code[48];
      snprintf(code, sizeof(code), "device_removed=0x887A00%02X", i);
      longan::telemetry_record_gfx_error(code);
    }
    CHECK(longan::telemetry_session_missing_imports().size() == 48 &&
              longan::telemetry_session_failed_loads().size() == 16 &&
              longan::telemetry_session_gfx_errors().size() == 24,
          "caps enforced: 48 missing_imports, 16 failed_loads, 24 gfx_errors");
  }

  // Recovered host faults in the mapping and PE32 entry wrappers keep a
  // module-relative signature in the existing launch record.
  {
    longan::telemetry_launch_input li;
    li.phase = longan::launch_phase::x86_execution;
    li.outcome = longan::launch_outcome::host_fault;
    li.code = 0xc0000005;
    li.fault_module = "C:\\private\\tiramisu.exe";
    li.fault_offset = "0x4321";
    CHECK(longan::telemetry_record_launch(local_state, true, li), "host fault queued");
    const auto files = longan::telemetry_queue_files(local_state);
    const std::string json = files.empty() ? "" : slurp(files.back());
    CHECK(json.find("\"fault_module\":\"tiramisu.exe\"") != std::string::npos &&
          json.find("\"fault_offset\":\"0x4321\"") != std::string::npos &&
          json.find("private") == std::string::npos, "host fault uses a module-relative signature");
    longan::telemetry_purge_queue(local_state);
  }

  // 6. 16KB record truncation order: missing_apis first, then failed_loads, then backtrace;
  //    preserve missing_imports, gfx_errors, settings, and scalar fields
  {
    // 6a. missing_apis truncated first while failed_loads, missing_imports, gfx_errors stay intact
    longan::telemetry_begin_session("BigCensusGame", "big.exe");
    for (int i = 0; i < 64; ++i) {
      std::string long_api = "VeryLongBridgeModuleName_" + std::to_string(i) + "_";
      long_api.append(120, 'X');
      longan::telemetry_record_missing_api(long_api);
    }
    for (int i = 0; i < 16; ++i) {
      std::string long_dll = "FailedDll_" + std::to_string(i) + "_";
      long_dll.append(110, 'D');
      long_dll += ".dll";
      longan::telemetry_record_failed_load(long_dll);
    }
    for (int i = 0; i < 40; ++i) {
      std::string long_imp = "imp_" + std::to_string(i) + "_";
      long_imp.append(120, 'I');
      long_imp += ".dll!Fn";
      longan::telemetry_record_missing_import(long_imp);
    }
    trt_telemetry_gfx_error("device_removed=0x887A0005");
    trt_telemetry_gfx_shader_fail();
    longan::telemetry_launch_input li;
    li.phase = longan::launch_phase::native_sealing;
    li.outcome = longan::launch_outcome::returned;
    li.code = 0;
    CHECK(longan::telemetry_record_launch(local_state, true, li),
          "oversized census record truncated and queued (6a)");
    auto files = longan::telemetry_queue_files(local_state);
    std::string body = files.empty() ? std::string() : slurp(files.back());
    CHECK(!body.empty() && body.size() <= longan::k_telemetry_max_record_bytes &&
              body.back() == '}' &&
              body.find("VeryLongBridgeModuleName_63_") == std::string::npos &&
              body.find("FailedDll_15_") != std::string::npos &&
              body.find("imp_39_") != std::string::npos &&
              body.find("\"gfx_errors\":[\"device_removed=0x887A0005\",\"shader_fail x1\"]") != std::string::npos,
          "truncation 6a drops missing_apis first while keeping failed_loads, missing_imports, gfx_errors");
    longan::telemetry_purge_queue(local_state);

    // 6b. When still > 16KB after dropping all missing_apis, failed_loads is truncated next
    //     while missing_imports and gfx_errors are preserved.
    longan::telemetry_begin_session("BigCensusGame2", "big2.exe");
    for (int i = 0; i < 10; ++i) {
      longan::telemetry_record_missing_api("Api_" + std::to_string(i) + "_" + std::string(120, 'A'));
    }
    for (int i = 0; i < 16; ++i) {
      std::string long_dll = "FailedDll2_" + std::to_string(i) + "_";
      long_dll.append(120, 'D');
      long_dll += ".dll";
      longan::telemetry_record_failed_load(long_dll);
    }
    for (int i = 0; i < 48; ++i) {
      std::string long_imp = "imp2_" + std::to_string(i) + "_";
      long_imp.append(100, '\\');
      long_imp.append(40, 'I');
      long_imp += ".dll!Fn";
      longan::telemetry_record_missing_import(long_imp);
    }
    for (int i = 0; i < 20; ++i) {
      std::string g = "gfx_" + std::to_string(i) + "_" + std::string(120, 'G');
      longan::telemetry_record_gfx_error(g);
    }
    CHECK(longan::telemetry_record_launch(local_state, true, li),
          "oversized census record truncated and queued (6b)");
    files = longan::telemetry_queue_files(local_state);
    body = files.empty() ? std::string() : slurp(files.back());
    CHECK(!body.empty() && body.size() <= longan::k_telemetry_max_record_bytes &&
              body.back() == '}' &&
              body.find("\"missing_apis\":[]") != std::string::npos &&
              body.find("FailedDll2_15_") == std::string::npos &&
              body.find("imp2_47_") != std::string::npos &&
              body.find("gfx_19_") != std::string::npos,
          "truncation 6b drops all missing_apis then truncates failed_loads while preserving missing_imports and gfx_errors");
    longan::telemetry_purge_queue(local_state);

    // 6c. Crash record: missing_apis -> failed_loads -> backtrace truncation order,
    //     preserving missing_imports, gfx_errors, settings, and scalar fields.
    longan::telemetry_begin_session("BigCrashGame", "bigcrash.exe");
    longan::telemetry_set_session_engine("universal");
    for (int i = 0; i < 30; ++i) {
      longan::telemetry_record_missing_api("CrashApi_" + std::to_string(i) + "_" + std::string(120, 'A'));
    }
    for (int i = 0; i < 16; ++i) {
      longan::telemetry_record_failed_load("CrashDll_" + std::to_string(i) + "_" + std::string(120, 'D') + ".dll");
    }
    for (int i = 0; i < 48; ++i) {
      std::string imp = "cimp_" + std::to_string(i) + "_";
      imp.append(75, '\\');
      imp += ".dll!Fn";
      longan::telemetry_record_missing_import(imp);
    }
    for (int i = 0; i < 24; ++i) {
      std::string gfx = "cgfx_" + std::to_string(i) + "_";
      gfx.append(75, '\\');
      longan::telemetry_record_gfx_error(gfx);
    }
    longan::telemetry_crash_input cci;
    cci.fault_code = 0xc0000005u;
    cci.fault_module = "[GUEST] bigcrash.exe";
    cci.fault_offset = "0x4444";
    cci.session_secs = 77;
    cci.app_mem_mb = 2048;
    for (int i = 0; i < 16; ++i) {
      std::string bt = "BtMod_" + std::to_string(i) + "_";
      bt.append(130, '"');
      bt += ".dll+0x1234";
      cci.backtrace.push_back(bt);
    }
    CHECK(longan::telemetry_record_crash(local_state, true, cci),
          "oversized crash record truncated and queued (6c)");
    files = longan::telemetry_queue_files(local_state);
    body = files.empty() ? std::string() : slurp(files.back());
    CHECK(!body.empty() && body.size() <= longan::k_telemetry_max_record_bytes &&
              body.back() == '}' &&
              body.find("\"missing_apis\":[]") != std::string::npos &&
              body.find("\"failed_loads\":[]") != std::string::npos &&
              body.find("BtMod_0_") != std::string::npos &&
              body.find("BtMod_15_") == std::string::npos &&
              body.find("cimp_47_") != std::string::npos &&
              body.find("cgfx_23_") != std::string::npos &&
              body.find("\"engine\":\"universal\"") != std::string::npos &&
              body.find("\"session_secs\":77") != std::string::npos &&
              body.find("\"app_mem_mb\":2048") != std::string::npos &&
              body.find("\"settings\":\"default_input=") != std::string::npos,
          "truncation 6c drops missing_apis, then failed_loads, then backtrace while preserving missing_imports, gfx_errors, settings, and scalars");
    longan::telemetry_purge_queue(local_state);
  }

  // 7. Queue max 50 files (drop oldest) & upload max 20 + stop on failure
  {
    longan::telemetry_begin_session("QueueGame", "q.exe");
    for (int i = 1; i <= 55; ++i) {
      longan::telemetry_launch_input li;
      li.phase = longan::launch_phase::native_entry;
      li.outcome = longan::launch_outcome::guest_exit;
      li.code = static_cast<uint32_t>(i);
      li.ts = 1700000000 + i;
      longan::telemetry_record_launch(local_state, true, li);
    }
    const auto files = longan::telemetry_queue_files(local_state);
    CHECK(files.size() == 50, "queue capped at 50 files");
    const std::string oldest_kept = slurp(files.front());
    const std::string newest_kept = slurp(files.back());
    CHECK(oldest_kept.find("\"code\":6,") != std::string::npos &&
              newest_kept.find("\"code\":55,") != std::string::npos,
          "oldest 5 dropped, codes 6..55 kept in order");

    // Stop on failure after 2 successes
    int seen = 0;
    const int sent1 = longan::telemetry_flush_queue(
        local_state, true, 20,
        [&](const std::string& url, const std::string& body) {
          ++seen;
          CHECK(!url.empty() && !body.empty(), "post_fn receives url and body");
          return seen <= 2;
        });
    CHECK(sent1 == 2 && longan::telemetry_queue_count(local_state) == 48,
          "upload stops on first failure and deletes only 2xx files");

    // Max 20 uploads per startup
    const int sent2 = longan::telemetry_flush_queue(
        local_state, true, 20,
        [](const std::string&, const std::string&) { return true; });
    CHECK(sent2 == 20 && longan::telemetry_queue_count(local_state) == 28,
          "upload caps at 20 per startup");

    // Flushing when opted out purges remaining 28 without sending
    int sent_when_off = 0;
    const int flushed_off = longan::telemetry_flush_queue(
        local_state, false, 20,
        [&](const std::string&, const std::string&) {
          ++sent_when_off;
          return true;
        });
    CHECK(flushed_off == 0 && sent_when_off == 0 &&
              longan::telemetry_queue_count(local_state) == 0,
          "flush when opted out sends nothing and purges queue");
  }

  // 8. Exact console model mapping + settings snapshot/cap/exclusions + dashboard JSON round-trip
  {
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_one)) == "one",
          "xbox_one maps to one");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_one_s)) == "one_s",
          "xbox_one_s maps to one_s");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_one_x)) == "one_x",
          "xbox_one_x maps to one_x");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_series_s)) == "series_s",
          "xbox_series_s maps to series_s");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_series_x)) == "series_x",
          "xbox_series_x maps to series_x");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::pc_desktop)) == "unknown",
          "pc_desktop maps to unknown");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::unknown)) == "unknown",
          "unknown maps to unknown");

    // Settings snapshot shape, exclusions, and 512-char cap
    longan::host_settings snap_in;
    snap_in.default_input = "pad2kbm";
    snap_in.mouse_speed = 75;
    snap_in.wheel_speed = 40;
    snap_in.pad_vibration = false;
    snap_in.input_deadzone = 20;
    snap_in.os_major = 10;
    snap_in.os_minor = 0;
    snap_in.os_build = 22621;
    snap_in.win11_personality = true;
    snap_in.write_watch = false;
    snap_in.steam_auth = false;
    snap_in.fsb_decode = true;
    snap_in.mods_enabled = false;
    snap_in.resolution_scale = 125;
    snap_in.frame_rate_cap = 120;
    snap_in.memory_budget_mb = 5120;
    snap_in.deferred_vmem_threshold_mb = 32;
    snap_in.vsync = false;
    snap_in.shader_cache = false;
    snap_in.audio_buffer_ms = 30;
    snap_in.texture_quality = 3;
    // Excluded fields (paths, names, user-identifying, UI/meta)
    snap_in.network_games_root = "\\\\SecretHost\\GamesShare";
    snap_in.mod_path = "C:\\Users\\Alice\\Mods";
    snap_in.mod_profile = "AliceProfile";
    snap_in.launch_args = "--user=Alice --path=C:\\Users\\Alice\\save";
    snap_in.required_services = "custom_priv_svc";
    snap_in.crash_report = true;
    snap_in.telemetry_prompt_done = true;
    snap_in.show_qr = false;
    snap_in.log_lines = 25;
    snap_in.show_fps = false;
    snap_in.show_sysinfo = true;
    snap_in.quick_menu_enabled = false;

    const std::string snap = longan::telemetry_settings_snapshot(snap_in);
    CHECK(!snap.empty() && snap.size() <= longan::k_telemetry_max_settings_bytes &&
              snap.find("default_input=pad2kbm;") == 0 &&
              snap.find(";mouse_speed=75;") != std::string::npos &&
              snap.find(";pad_vibration=0;") != std::string::npos &&
              snap.find(";win11_personality=1;") != std::string::npos &&
              snap.find(";fsb_decode=1;") != std::string::npos &&
              snap.find(";mods_enabled=0;") != std::string::npos &&
              snap.find(";resolution_scale=125;") != std::string::npos &&
              snap.find(";memory_budget_mb=5120;") != std::string::npos &&
              snap.find(";vsync=0;") != std::string::npos &&
              snap.find(";texture_quality=3") != std::string::npos,
          "settings snapshot serializes compact key=value;... within 512 chars");
    CHECK(snap.find("network_games_root") == std::string::npos &&
              snap.find("SecretHost") == std::string::npos &&
              snap.find("mod_path") == std::string::npos &&
              snap.find("mod_profile") == std::string::npos &&
              snap.find("Alice") == std::string::npos &&
              snap.find("launch_args") == std::string::npos &&
              snap.find("required_services") == std::string::npos &&
              snap.find("custom_priv_svc") == std::string::npos &&
              snap.find("crash_report") == std::string::npos &&
              snap.find("telemetry_prompt_done") == std::string::npos &&
              snap.find("show_qr") == std::string::npos &&
              snap.find("log_lines") == std::string::npos &&
              snap.find("show_fps") == std::string::npos &&
              snap.find("show_sysinfo") == std::string::npos &&
              snap.find("quick_menu_enabled") == std::string::npos,
          "settings snapshot excludes paths, names, user-identifying strings, and UI/meta fields");

    snap_in.default_input = "C:\\Users\\Bob";
    const std::string sanitized_input_snap = longan::telemetry_settings_snapshot(snap_in);
    CHECK(sanitized_input_snap.find("Bob") == std::string::npos &&
              sanitized_input_snap.find("default_input=unknown;") == 0,
          "non-enum default_input sanitized to unknown");

    // 512-char cap enforced when recording oversized settings string
    longan::telemetry_begin_session("SettingsCapGame", "capset.exe");
    longan::telemetry_launch_input cap_li;
    cap_li.phase = longan::launch_phase::native_entry;
    cap_li.outcome = longan::launch_outcome::guest_exit;
    cap_li.code = 0;
    for (int i = 0; i < 40; ++i) {
      if (!cap_li.settings.empty()) cap_li.settings.push_back(';');
      cap_li.settings += "setting_key_" + std::to_string(i) + "=" + std::to_string(i * 10);
    }
    CHECK(longan::telemetry_record_launch(local_state, true, cap_li),
          "launch record with oversized settings queued");
    const auto cap_files = longan::telemetry_queue_files(local_state);
    const std::string cap_json = cap_files.empty() ? std::string() : slurp(cap_files.back());
    const std::string recorded_settings = extract_json_string_field(cap_json, "settings");
    CHECK(!recorded_settings.empty() &&
              recorded_settings.size() <= longan::k_telemetry_max_settings_bytes &&
              recorded_settings.back() != ';' &&
              recorded_settings.find("setting_key_0=0") == 0,
          "recorded settings field clamped cleanly to <= 512 chars");
    longan::telemetry_purge_queue(local_state);

    longan::settings_load(local_state);
    const auto def = longan::settings_get_global();
    CHECK(!def.crash_report && !def.telemetry_prompt_done,
          "crash_report and telemetry_prompt_done default to false");

    auto updated = def;
    updated.telemetry_prompt_done = true;
    updated.crash_report = true;
    CHECK(longan::settings_store(updated, local_state), "settings_store saves prompt+opt-in");
    longan::settings_load(local_state);
    const auto reloaded = longan::settings_get_global();
    CHECK(reloaded.telemetry_prompt_done && reloaded.crash_report,
          "settings_load restores telemetry_prompt_done and crash_report");

    // ---- Detection completeness: progress / last events / survived
    // exceptions / peak memory / presents / missing-API call counts ----
    longan::telemetry_begin_session("C:\\Games\\DeepGame", "deep.exe");
    CHECK(longan::telemetry_session_report_id().empty(), "a new session has no queued report to link");
    longan::telemetry_mark_progress("device11");
    longan::telemetry_mark_progress("first_frame");
    longan::telemetry_mark_progress("device11");  // duplicate: recorded once
    trt_telemetry_progress("steam");
    trt_telemetry_exception(0xe06d7363u);
    longan::telemetry_record_exception(0xe06d7363u);
    longan::telemetry_record_exception(0x406d1388u);
    longan::telemetry_record_missing_api("test.dll!Foo");
    longan::telemetry_record_missing_api("test.dll!Foo");
    longan::telemetry_record_failed_load("missing.dll");
    const auto prog = longan::telemetry_session_progress();
    CHECK(prog.size() == 3 && prog[0] == "device11" && prog[1] == "first_frame" &&
              prog[2] == "steam",
          "progress milestones ordered and deduplicated");
    const auto excs = longan::telemetry_session_exc_seen();
    CHECK(excs.size() == 2 && excs[0] == "0xe06d7363 x2" &&
              excs[1] == "0x406d1388",
          "survived-exception census counts repeats");
    const auto evs = longan::telemetry_session_last_events();
    CHECK(evs.size() == 7 && evs[0] == "ms:device11" &&
              evs[1] == "ms:first_frame" && evs[2] == "ms:steam" &&
              evs[3] == "exc:0xe06d7363" && evs[4] == "exc:0x406d1388" &&
              evs[5] == "api:test.dll!Foo" && evs[6] == "loadfail:missing.dll",
          "last-events ring narrates the session in order");
    trt_telemetry_guard("valid_file_handle", 0x1bad);
    longan::telemetry_crash_input dci;
    dci.fault_code = 0xc0000005;
    dci.fault_addr = "0x1a2b3";
    dci.fault_access = "w:0x10@lua51.dll+0x55ec0";
    dci.fault_regs = "rip=7ff600005ec0 rsp=14f8d0 rbp=14f920 rax=0 rbx=10 "
                     "rcx=20 rdx=30 rsi=40 rdi=50 r8=60 r9=70 r10=80 r11=90 "
                     "r12=a0 r13=b0 r14=c0 r15=d0";
    dci.thread_id = 4242;
    dci.fault_thread = "guest";
    dci.app_version = "0.2.6.1";
    dci.console_family = "series_s";
    dci.os_build = 26100;
    dci.ts = 1796242929;
    CHECK(longan::telemetry_record_crash(local_state, true, dci),
          "deep crash record queued");
    const auto dfiles = longan::telemetry_queue_files(local_state);
    const std::string djson2 = dfiles.empty() ? std::string() : slurp(dfiles.back());
    const auto report_id = longan::telemetry_session_report_id();
    CHECK(looks_like_uuid_v4(report_id) && report_id != uuid1 &&
          djson2.find("\"launch_id\":\"" + report_id + '"') != std::string::npos,
          "queued crash records expose a per-launch reference distinct from the install ID");
    CHECK(djson2.find("\"progress\":[\"device11\",\"first_frame\",\"steam\"]") !=
                  std::string::npos &&
              djson2.find("\"exc_seen\":[\"0xe06d7363 x2\",\"0x406d1388\"]") !=
                  std::string::npos &&
              djson2.find("\"last_events\":[\"ms:device11\"") != std::string::npos &&
              djson2.find("\"loadfail:missing.dll\"]") != std::string::npos &&
              djson2.find("\"missing_apis\":[\"test.dll!Foo x2\"]") !=
                  std::string::npos &&
              djson2.find("\"peak_mem_mb\":") != std::string::npos &&
              djson2.find("\"presents\":0") != std::string::npos &&
              djson2.find("\"fault_addr\":\"0x1a2b3\"") != std::string::npos &&
              djson2.find("\"fault_access\":\"w:0x10@lua51.dll+0x55ec0\"") !=
                  std::string::npos &&
              djson2.find("\"fault_regs\":\"rip=7ff600005ec0 rsp=14f8d0") !=
                  std::string::npos &&
              djson2.find("r15=d0\"") != std::string::npos &&
              djson2.find("\"thread_id\":4242") != std::string::npos &&
              djson2.find("\"fault_thread\":\"guest\"") != std::string::npos &&
              djson2.find("\"guard_hit\":\"valid_file_handle h=0x1bad\"") !=
                  std::string::npos &&
              djson2.find("\"last_api\":\"") != std::string::npos &&
              djson2.find("\"loaded_modules\":[") != std::string::npos,
          "crash JSON carries progress, exc census, last events, counts, peak mem, presents, fault detail, guard hit");
    {
      // guest_exit records carry the exit caller + resolved caller module.
      longan::telemetry_launch_input xli;
      xli.outcome = longan::launch_outcome::guest_exit;
      xli.code = 127;
      xli.fault_module = "GameAssembly.dll";
      xli.fault_offset = "0x1234";
      xli.exit_caller = "[GUEST] GameAssembly.dll+0x1234";
      CHECK(longan::telemetry_record_launch(local_state, true, xli),
            "exit record queued");
      const auto xfiles = longan::telemetry_queue_files(local_state);
      const std::string xjson = xfiles.empty() ? std::string() : slurp(xfiles.back());
      CHECK(xjson.find("\"launch_id\":\"" + report_id + '"') != std::string::npos,
            "crash and launch records from the same run share the same reference");
      CHECK(xjson.find("\"exit_caller\":\"[GUEST] GameAssembly.dll+0x1234\"") !=
                    std::string::npos &&
                xjson.find("\"fault_module\":\"GameAssembly.dll\"") !=
                    std::string::npos,
            "guest_exit JSON names the ExitProcess caller");
      longan::telemetry_purge_queue(local_state);
    }
    {
      // Fault detail file round-trips (the prev-session host-fault channel).
      const longan::launch_fault_detail din{0xc0000005u, 0x1a2b3ull, 4242u};
      CHECK(longan::launch_fault_detail_write(local_state, din),
            "fault detail written");
      longan::launch_fault_detail dout;
      CHECK(longan::launch_fault_detail_read(local_state, &dout) &&
                dout.code == din.code && dout.addr == din.addr &&
                dout.tid == din.tid,
            "fault detail round-trips code/addr/tid");
      CHECK(longan::launch_fault_detail_write(local_state, {}),
            "fault detail cleared");
      longan::launch_fault_detail dout2;
      CHECK(longan::launch_fault_detail_read(local_state, &dout2) &&
                dout2.code == 0 && dout2.addr == 0 && dout2.tid == 0,
            "cleared fault detail reads back zeroed");
    }
    longan::telemetry_purge_queue(local_state);

    const std::string djson = longan::dashboard_settings_json(reloaded);
    CHECK(djson.find("\"crash_report\":true") != std::string::npos,
          "dashboard_settings_json exports crash_report");
    auto toggled = reloaded;
    CHECK(longan::apply_dashboard_settings("{\"crash_report\":false}", toggled) &&
              !toggled.crash_report,
          "apply_dashboard_settings updates crash_report");
  }

  // 9. Observer: resolver OS fall-throughs are censused as missing
  //    APIs under their real names (the 0xC0000008 identification
  //    channel); GetProcAddress NULLs are censused as missing imports
  //    by section B (the exit-127 identification channel).
  {
    longan::telemetry_begin_session("ObsGame", "obs.exe");
    longan::telemetry_observe_log(
        "modtrace: fallback kernel32.dll!GetDiBits -> system (no bridge impl)");
    longan::telemetry_observe_log(
        "kernel32: GetProcAddress(unityplayer.dll!SomeEntry) -> NULL");
    longan::telemetry_observe_log(
        "ntdll: LdrGetProcedureAddress(kernel32.dll!OtherEntry) -> 0xc000007a");
    longan::telemetry_observe_log(
        "ntdll: LdrGetProcedureAddress(wsock32.dll!#12) -> 0x00000000");
    const auto apis = longan::telemetry_session_missing_apis();
    bool saw_fb = false;
    for (const auto& hit : apis) {
      if (hit.name == "kernel32.dll!GetDiBits (os fallback)") saw_fb = true;
    }
    const auto imports = longan::telemetry_session_missing_imports();
    bool saw_gp = false;
    for (const auto& imp : imports) {
      if (imp == "unityplayer.dll!SomeEntry") saw_gp = true;
    }
    CHECK(saw_fb && saw_gp,
          "observer censuses OS fall-throughs and GetProcAddress NULLs by name");
    CHECK(imports.size() == 2 && imports[1] == "kernel32.dll!OtherEntry",
          "observer names the failed native lookup only");
    const auto events = longan::telemetry_session_last_events();
    CHECK(!events.empty() && events.back() == "ldr:wsock32.dll!#12",
          "observer includes successful native loader resolution in the event tail");
  }

  // 9b. Live runtime bridge -> telemetry observer harvest:
  //     unknown-handle GetProcAddress(!img) and LdrGetProcedureAddress
  //     STATUS_DLL_NOT_FOUND (0xc0000135) must both harvest as missing_imports.
  {
    longan::telemetry_begin_session("ObsMuck", "muck.exe");
    trt_backend be{};
    be.alloc = [](size_t bytes, u64) -> void* {
      void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      return p == MAP_FAILED ? nullptr : p;
    };
    be.protect = [](void*, size_t, unsigned) -> int { return 0; };
    be.release = [](void* base, size_t bytes) {
      if (base && bytes) munmap(base, bytes);
    };
    be.log = [](const char* line) { longan::telemetry_observe_log(line); };
    trt_bridge_boot(&be);
    trt_bridge_register_kernel32();

    void* unknown_h = reinterpret_cast<void*>(uintptr_t(0x1000));
    CHECK(trt_GetProcAddress(unknown_h, "MuckDelayMissing") == nullptr,
          "live unknown-handle GetProcAddress still returns NULL");

    struct ansi_str { u16 len, max; u32 pad; const char* buf; };
    auto ldr = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*, const ansi_str*, u32, void**)>(
        trt_resolve_export("ntdll.dll", "LdrGetProcedureAddress", 0));
    void* out = nullptr;
    const ansi_str ldr_sym{14, 15, 0, "MuckLdrMissing"};
    CHECK(ldr && ldr(unknown_h, &ldr_sym, 0, &out) == 0xC0000135u,
          "live unknown-handle LdrGetProcedureAddress returns 0xC0000135");

    longan::telemetry_observe_log(
        "ntdll: LdrGetProcedureAddress(custom.dll@0x2000!DirectLdr0135) -> 0xc0000135");

    const auto imports = longan::telemetry_session_missing_imports();
    auto has_imp = [&](const std::string& target) {
      for (const auto& imp : imports) {
        if (imp == target) return true;
      }
      return false;
    };
    CHECK(has_imp("handle=0x1000!MuckDelayMissing"),
          "observer harvests unknown-handle GetProcAddress failure into missing_imports");
    CHECK(has_imp("handle=0x1000!MuckLdrMissing") &&
              has_imp("custom.dll@0x2000!DirectLdr0135"),
          "observer harvests LdrGetProcedureAddress 0xc0000135 into missing_imports");
  }

  // 6. e127log: Mono unhandled-exception lines ship in last_events, and
  //     the launch record carries the exit-GPA tail (the bridge ring
  //     still holds section 5's live unknown-handle misses).
  {
    longan::telemetry_begin_session("MonoGame", "mono.exe");
    longan::telemetry_observe_log(
        "mono: unhandled exception System.NullReferenceException: Object reference not set");
    longan::telemetry_observe_log(
        "mono: unhandled exception (object unreadable at 0x1234)");
    const auto events = longan::telemetry_session_last_events();
    bool has_mono = false, has_unreadable = false;
    for (const auto& e : events) {
      if (e.find("mono:System.NullReferenceException: Object reference not set") !=
          std::string::npos)
        has_mono = true;
      if (e.find("mono:(object unreadable at 0x1234)") != std::string::npos)
        has_unreadable = true;
    }
    CHECK(has_mono, "mono unhandled-exception line ships in last_events");
    CHECK(has_unreadable, "mono unreadable-object line ships in last_events");
    longan::telemetry_observe_log(
        "trt: FAIL NO_BASE (fixed base required but unavailable): VirtualAlloc/map failed");
    longan::telemetry_observe_log(
        "trt: FAIL SECTION_BOUNDS (section hdr points outside file/image): section 3 raw out of file");
    bool has_nobase = false, has_bounds = false;
    for (const auto& e : longan::telemetry_session_last_events()) {
      if (e == "mapfail:NO_BASE:VirtualAlloc/map failed") has_nobase = true;
      if (e.rfind("mapfail:SECTION_BOUNDS:section 3", 0) == 0) has_bounds = true;
      CHECK(e.size() <= 72, "last_events entry survives server 72-char cap");
    }
    CHECK(has_nobase, "code-7 NO_BASE loader detail ships in last_events");
    CHECK(has_bounds, "other loader FAIL detail ships in last_events");

    longan::telemetry_launch_input li;
    li.game = "MonoGame";
    li.exe = "mono.exe";
    li.phase = longan::launch_phase::native_entry;
    li.outcome = longan::launch_outcome::guest_exit;
    li.code = 127;
    CHECK(longan::telemetry_record_launch(local_state, true, li),
          "e127 launch record queued");
    const auto files = longan::telemetry_queue_files(local_state);
    CHECK(!files.empty(), "e127 launch record file exists");
    const std::string launch_json = slurp(files.back());
    CHECK(launch_json.find("\"exit_gpa\":[") != std::string::npos &&
              launch_json.find("handle=0x1000!MuckDelayMissing") != std::string::npos &&
              launch_json.find("handle=0x1000!MuckLdrMissing") != std::string::npos,
          "launch JSON exit_gpa carries the failed-lookup tail");
    CHECK(launch_json.find("\"code\":127") != std::string::npos,
          "launch JSON carries the exit-127 code");
  }

  // 7. Priority diagnostics survive ordinary-event noise: a mono:/fault:
  //    event noted early must still ship after >10 later api:/ms: events,
  //    and every priority event fits the server 72-char cap.
  {
    longan::telemetry_begin_session("ClusterGame", "cluster.exe");
    longan::telemetry_observe_log(
        "mono: unhandled exception System.EntryPointNotFoundException: "
        "a very long missing method name that would exceed the cap easily");
    longan::telemetry_note_event("fault:0xc0000008:ntdll.dll+0x1234");
    longan::telemetry_note_event("fault:frame1:UnityPlayer.dll+0xabcde");
    for (int i = 0; i < 40; ++i) {
      char buf[64];
      snprintf(buf, sizeof(buf), "api:kernel32.dll!NoiseApi%d", i);
      longan::telemetry_note_event(buf);
    }
    const auto events = longan::telemetry_session_last_events();
    bool has_mono = false, has_fault = false, has_frame = false;
    for (const auto& e : events) {
      if (e.rfind("mono:System.EntryPointNotFoundException", 0) == 0)
        has_mono = true;
      if (e == "fault:0xc0000008:ntdll.dll+0x1234") has_fault = true;
      if (e == "fault:frame1:UnityPlayer.dll+0xabcde") has_frame = true;
      if (e.rfind("mono:", 0) == 0 || e.rfind("fault:", 0) == 0)
        CHECK(e.size() <= 72, "priority event fits server 72-char cap");
    }
    CHECK(events.size() == 10, "last_events still capped at 10");
    CHECK(has_mono, "mono diagnostic survives 40 ordinary events");
    CHECK(has_fault, "fault diagnostic survives 40 ordinary events");
    CHECK(has_frame, "fault frame survives 40 ordinary events");
  }

  {
    longan::telemetry_begin_session("Burst", "burst.exe");
    longan::telemetry_observe_log("mono: unhandled exception FirstError: stale");
    longan::telemetry_observe_log("mono: unhandled exception SecondError: detail");
    longan::telemetry_observe_log("trt: FAIL NO_BASE (fixed base): occupied");
    for (int i = 0; i < 80; ++i)
      longan::telemetry_note_event("fault:frame" + std::to_string(i));
    const auto events = longan::telemetry_session_last_events();
    CHECK(events.size() == 10 && events[0] == "mono:SecondError: detail" &&
          events[1] == "mapfail:NO_BASE:occupied" && events.back() == "fault:frame79",
          "distinct diagnostic families survive fault bursts in original order");
    CHECK(longan::telemetry_session_last_events(0).empty(), "empty tail requested");
    const auto one = longan::telemetry_session_last_events(1);
    CHECK(one.size() == 1 && one.front() == "fault:frame79", "one slot holds newest diagnostic");
    longan::telemetry_begin_session("New", "new.exe");
    CHECK(longan::telemetry_session_last_events().empty(), "no diagnostic leaks between launches");
    longan::telemetry_note_x86_stop(3, 0x4012ab);
    for (int i = 0; i < 50; ++i)
      longan::telemetry_note_event("trace:" + std::to_string(i));
    longan::telemetry_launch_input stop;
    stop.outcome = longan::launch_outcome::returned;
    stop.code = 19;
    longan::telemetry_purge_queue(local_state);
    CHECK(longan::telemetry_record_launch(local_state, true, stop), "PE32 stop queued");
    const auto files = longan::telemetry_queue_files(local_state);
    CHECK(files.size() == 1 && slurp(files.front()).find("fault:x86:status=3:eip=004012ab") !=
              std::string::npos, "PE32 status and guest EIP reach launch JSON");
  }

  // 8. Exit-127 diagnostics: MessageBoxW/A, FatalAppExitA/W, guest-dbg
  //    flush on non-zero guest_exit (and silent on code=0), path
  //    redaction, and pre-exit API tail.
  {
    longan::telemetry_begin_session("UnityE127", "BALDI.exe");
    longan::telemetry_observe_log(
        "user32: MessageBoxW [Error] Failed to load C:\\Users\\ben\\BALDI_Data\\boot.config -> ID_OK (no modal UI on console)");
    longan::telemetry_observe_log("guest-dbg: UnityPlayer early abort in C:\\Games\\Baldi\\UnityPlayer.dll");
    // On clean exit (code=0), guest-dbg should NOT be flushed into last_events.
    longan::telemetry_purge_queue(local_state);
    longan::telemetry_launch_input clean_li;
    clean_li.game = "UnityE127";
    clean_li.exe = "BALDI.exe";
    clean_li.outcome = longan::launch_outcome::guest_exit;
    clean_li.code = 0;
    CHECK(longan::telemetry_record_launch(local_state, true, clean_li), "clean exit launch queued");
    const auto clean_files = longan::telemetry_queue_files(local_state);
    const std::string clean_json = slurp(clean_files.back());
    CHECK(clean_json.find("msgbox:[Error] Failed to load boot.config") != std::string::npos,
          "MessageBoxW captured as priority msgbox: event with path redacted");
    CHECK(clean_json.find("Users") == std::string::npos,
          "MessageBoxW path directory stripped for privacy");
    CHECK(clean_json.find("dbg:") == std::string::npos,
          "guest-dbg is not flushed into last_events on clean code=0 exit");

    // On exit-127, guest-dbg IS flushed and survives >20 ordinary events.
    for (int i = 0; i < 25; ++i)
      longan::telemetry_note_event("api:noise" + std::to_string(i));
    longan::telemetry_purge_queue(local_state);
    longan::telemetry_launch_input e127_li;
    e127_li.game = "UnityE127";
    e127_li.exe = "BALDI.exe";
    e127_li.outcome = longan::launch_outcome::guest_exit;
    e127_li.code = 127;
    CHECK(longan::telemetry_record_launch(local_state, true, e127_li), "exit-127 launch queued");
    const auto e127_files = longan::telemetry_queue_files(local_state);
    const std::string e127_json = slurp(e127_files.back());
    CHECK(e127_json.find("msgbox:[Error] Failed to load boot.config") != std::string::npos,
          "msgbox: priority event survives noise burst on exit-127");
    CHECK(e127_json.find("dbg:UnityPlayer early abort in UnityPlayer.dll") != std::string::npos,
          "guest-dbg flushed as dbg: priority event on exit-127 with path redacted");
    CHECK(e127_json.find("Games") == std::string::npos,
          "guest-dbg path directory stripped for privacy");

    // FatalAppExitW log line also maps to msgbox:fatal:.
    longan::telemetry_begin_session("FatalGame", "fatal.exe");
    longan::telemetry_observe_log("kernel32: FatalAppExitW: fatal player init");
    const auto fev = longan::telemetry_session_last_events();
    CHECK(fev.size() == 1 && fev[0] == "msgbox:fatal:fatal player init",
          "FatalAppExitW captured as msgbox:fatal: priority event");

    // MessageBoxIndirectW log line maps to msgbox: with style stripped & path redacted.
    longan::telemetry_begin_session("IndirectGame", "ind.exe");
    longan::telemetry_observe_log(
        "user32: MessageBoxIndirectW [Unity] Missing D:\\Games\\Hollow\\data.unity3d (style=0x00000010) -> ID_OK (no modal UI on console)");
    const auto iev = longan::telemetry_session_last_events();
    CHECK(iev.size() == 1 && iev[0] == "msgbox:[Unity] Missing data.unity3d",
          "MessageBoxIndirectW captured with style stripped and path redacted");

    // All 5 exit-127 diagnostic families survive 10-slot last_events cap together,
    // with exit:frame1 preserved over exit:frame2.
    longan::telemetry_begin_session("AllFamilies", "BALDI.exe");
    longan::telemetry_observe_log("user32: MessageBoxW [Err] init failed -> ID_OK");
    longan::telemetry_note_event("exit:frame2:UnityPlayer.dll+0x2222");
    longan::telemetry_note_event("exit:frame1:UnityPlayer.dll+0x1111");
    longan::telemetry_note_event("dbg:player init aborted");
    longan::telemetry_note_event("exit:err=127");
    longan::telemetry_note_event("exit:apis:CreateWindowExW,MessageBoxW");
    for (int i = 0; i < 25; ++i)
      longan::telemetry_note_event("api:noise" + std::to_string(i));
    const auto all_ev = longan::telemetry_session_last_events(10);
    auto has_ev = [&](const char* sub) {
      for (const auto& s : all_ev) if (s.find(sub) != std::string::npos) return true;
      return false;
    };
    CHECK(has_ev("msgbox:[Err] init failed"), "5-family survival: msgbox: kept");
    CHECK(has_ev("exit:frame1:UnityPlayer.dll+0x1111"), "5-family survival: exit:frame1 kept");
    CHECK(has_ev("dbg:player init aborted"), "5-family survival: dbg: kept");
    CHECK(has_ev("exit:err=127"), "5-family survival: exit:err= kept");
    CHECK(has_ev("exit:apis:CreateWindowExW,MessageBoxW"), "5-family survival: exit:apis: kept");
  }

  // 8. Instrumentation (2026-12-22): failed-resolution ring dedupes with
  //    move-to-newest, holds 32, and records failed LoadLibrary + called
  //    delay-load thunks; launch records carry fault_access/fault_regs.
  {
    gap_trace_begin_launch();
    for (int i = 0; i < 8; ++i)
      trt_failed_gpa_record("kernel32.dll!SetSearchPathMode");
    trt_failed_gpa_record("unityplayer.dll!DStorageSDKVersion");
    trt_failed_gpa_record("kernel32.dll!SetSearchPathMode");
    char ring_buf[32 * 128];
    int n = trt_telemetry_failed_gpa_tail(ring_buf, (int)sizeof(ring_buf));
    CHECK(n == 2 &&
              std::string(ring_buf) ==
                  "unityplayer.dll!DStorageSDKVersion\n"
                  "kernel32.dll!SetSearchPathMode",
          "instrumentation: ring dedupe collapses repeats, newest last");
    gap_trace_begin_launch();
    for (int i = 0; i < 40; ++i) {
      char e[64];
      snprintf(e, sizeof(e), "mod%d.dll!Sym%d", i, i);
      trt_failed_gpa_record(e);
    }
    n = trt_telemetry_failed_gpa_tail(ring_buf, (int)sizeof(ring_buf));
    const std::string ring(ring_buf);
    CHECK(n == 32 && ring.rfind("mod8.dll!Sym8", 0) == 0 &&
              ring.find("mod39.dll!Sym39") != std::string::npos &&
              ring.find("mod7.dll!Sym7") == std::string::npos,
          "instrumentation: ring holds last 32 distinct failures");

    // Failed LoadLibrary (A wrapper -> W impl) names leaf + error.
    gap_trace_begin_launch();
    auto load_a = reinterpret_cast<void* (TRT_GUEST_ABI*)(const char*)>(
        trt_resolve_export("kernel32.dll", "LoadLibraryA", 0));
    CHECK(load_a && load_a("NoSuchPluginXYZ.dll") == nullptr,
          "instrumentation: LoadLibraryA missing DLL returns NULL");
    n = trt_telemetry_failed_gpa_tail(ring_buf, (int)sizeof(ring_buf));
    CHECK(n >= 1 &&
              std::string(ring_buf).find("load:NoSuchPluginXYZ.dll:err=") !=
                  std::string::npos,
          "instrumentation: failed LoadLibrary recorded with leaf + err");

    // Called delay-load thunk names module + symbol.
    gap_trace_begin_launch();
    trt_backend be{};
    be.alloc = [](size_t bytes, u64) -> void* {
      void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      return p == MAP_FAILED ? nullptr : p;
    };
    be.protect = [](void* base, size_t bytes, unsigned) -> int {
      return mprotect(base, bytes, PROT_READ | PROT_EXEC);
    };
    be.release = [](void* base, size_t bytes) {
      if (base && bytes) munmap(base, bytes);
    };
    be.log = [](const char*) {};
    void* thunk = trt_thunk_make(&be, "DELAY", "d3dcompiler_47.dll",
                                 "D3DCompileNoSuch");
    CHECK(thunk != nullptr, "instrumentation: delay thunk created");
    if (thunk) {
      auto call = reinterpret_cast<u64 (*)()>(thunk);
      CHECK(call() == 0, "instrumentation: delay thunk returns 0");
    }
    n = trt_telemetry_failed_gpa_tail(ring_buf, (int)sizeof(ring_buf));
    CHECK(n == 1 &&
              std::string(ring_buf) == "delay:d3dcompiler_47.dll!D3DCompileNoSuch",
          "instrumentation: called delay-load thunk recorded");

    // Success-evidence prefixes (stub:/synth-load:/import:/exit:via=)
    // survive host sanitize and serialize inside exit_gpa unchanged:
    // printable ASCII, no new top-level key, under the 96-char ingest cap.
    trt_failed_gpa_record("synth-load:bink2w64.dll");
    trt_failed_gpa_record("stub:bink2w64.dll!BinkGetError");
    trt_failed_gpa_record("import:no_such_import_xyz.dll!MissingStaticSym");
    trt_failed_gpa_record("exit:via=crt_exit");

    // Launch record: fault_access/fault_regs + exit_gpa carries load/delay.
    longan::telemetry_begin_session("BalatroLike", "balatro.exe");
    longan::telemetry_note_event("fault:acc=w:0x10@lua51.dll+0x55ec0");
    longan::telemetry_launch_input fli;
    fli.phase = longan::launch_phase::native_entry;
    fli.outcome = longan::launch_outcome::guest_fault;
    fli.code = 0xc0000005;
    fli.fault_module = "lua51.dll";
    fli.fault_offset = "0x55ec0";
    fli.fault_access = "w:0x10@lua51.dll+0x55ec0";
    fli.fault_regs = "rip=7ff600005ec0 rsp=14f8d0 rax=0";
    CHECK(longan::telemetry_record_launch(local_state, true, fli),
          "instrumentation: guest_fault launch record queued");
    const auto ffiles = longan::telemetry_queue_files(local_state);
    const std::string fjson = ffiles.empty() ? std::string() : slurp(ffiles.back());
    CHECK(fjson.find("\"fault_access\":\"w:0x10@lua51.dll+0x55ec0\"") !=
                  std::string::npos &&
              fjson.find("\"fault_regs\":\"rip=7ff600005ec0") !=
                  std::string::npos &&
              fjson.find("fault:acc=w:0x10@lua51.dll+0x55ec0") !=
                  std::string::npos &&
              fjson.find("\"delay:d3dcompiler_47.dll!D3DCompileNoSuch\"") !=
                  std::string::npos,
          "instrumentation: launch JSON carries access, regs, acc event, delay entry");
    CHECK(fjson.find("synth-load:bink2w64.dll") != std::string::npos &&
              fjson.find("stub:bink2w64.dll!BinkGetError") != std::string::npos &&
              fjson.find("import:no_such_import_xyz.dll!MissingStaticSym") !=
                  std::string::npos &&
              fjson.find("exit:via=crt_exit") != std::string::npos,
          "instrumentation: launch JSON exit_gpa carries stub/synth-load/import/exit:via");
  }


  // 9. Perf instrumentation (2026-12-22, audit fix #1): phase timestamps,
  //    frame-time histogram, shader/IO counters, serialized as perf:...
  //    lines inside progress/last_events (no new top-level keys).
  {
    longan::telemetry_begin_session("PerfGame", "perf.exe");
    CHECK(longan::telemetry_perf_summary().empty(),
          "perf: empty session emits no perf lines");
    longan::telemetry_perf_mark_phase_ms(longan::perf_phase::load, 1200);
    longan::telemetry_perf_mark_phase_ms(longan::perf_phase::synthesize, 300);
    longan::telemetry_perf_mark_phase_ms(longan::perf_phase::load, 9999);
    // 100 frames: 1x4ms, 90x16ms, 5x20ms, 3x33ms, 1x120ms.
    longan::telemetry_perf_frame_us(4000);
    for (int i = 0; i < 90; ++i) longan::telemetry_perf_frame_us(16000);
    for (int i = 0; i < 5; ++i) longan::telemetry_perf_frame_us(20000);
    for (int i = 0; i < 3; ++i) longan::telemetry_perf_frame_us(33000);
    longan::telemetry_perf_frame_us(120000);
    longan::telemetry_perf_frame_us(20000000);  // >10s pause: excluded
    longan::telemetry_perf_shader_compile(5000, true);
    longan::telemetry_perf_shader_compile(15000, false);
    longan::telemetry_perf_shader_cache(true);
    longan::telemetry_perf_shader_cache(true);
    longan::telemetry_perf_shader_cache(false);
    longan::telemetry_perf_io(false, 2048, 3000);
    longan::telemetry_perf_io(false, 1024, 1000);
    longan::telemetry_perf_io(true, 4096, 2000);
    const auto perf = longan::telemetry_perf_summary();
    CHECK(perf.size() == 5, "perf: summary has ph/ft/fh/sh/io lines");
    if (perf.size() == 5) {
      CHECK(perf[0] == "perf:ph=load:1200,synth:300,fp:-",
            "perf: phase line, first mark wins, fp unset");
      CHECK(perf[1] == "perf:ft=n=100,avg10=176,p95=25,mx=120",
            "perf: frame count/avg/p95-bucket/max exact");
      CHECK(perf[2] == "perf:fh=1,90,5,3,0,0,1",
            "perf: histogram buckets exact, >10s pause excluded");
      CHECK(perf[3] == "perf:sh=c=2,ms=20,mx=15,hit=2,miss=1,fail=1",
            "perf: shader compile/cache counters exact");
      CHECK(perf[4] == "perf:io=r=2,rbk=3,w=1,wbk=4,ms=6,mx=3",
            "perf: IO counters exact");
    }
    bool perf_capped = true;
    for (const auto& line : perf) perf_capped = perf_capped && line.size() <= 72;
    CHECK(perf_capped, "perf: every line survives server 72-char cap");

    // Record merge: perf lines land in BOTH progress and last_events within
    // caps, priority diagnostics are not evicted for perf data.
    for (int i = 0; i < 20; ++i)
      longan::telemetry_mark_progress("m" + std::to_string(i));
    longan::telemetry_note_event("fault:acc=w:0x10@perf.dll+0x1");
    for (int i = 0; i < 20; ++i)
      longan::telemetry_note_event("api:noise" + std::to_string(i));
    longan::telemetry_launch_input pli;
    pli.phase = longan::launch_phase::native_entry;
    pli.outcome = longan::launch_outcome::returned;
    CHECK(longan::telemetry_record_launch(local_state, true, pli),
          "perf: launch record queued");
    const auto pfiles = longan::telemetry_queue_files(local_state);
    const std::string pjson = pfiles.empty() ? std::string() : slurp(pfiles.back());
    auto count_occ = [&pjson](const char* needle) {
      size_t n = 0, pos = 0;
      while ((pos = pjson.find(needle, pos)) != std::string::npos) {
        ++n; pos += strlen(needle);
      }
      return n;
    };
    CHECK(count_occ("perf:ph=load:1200") == 2 &&
              count_occ("perf:fh=1,90,5,3,0,0,1") == 2 &&
              count_occ("perf:io=r=2") == 2,
          "perf: lines ride both progress and last_events in JSON");
    CHECK(pjson.find("fault:acc=w:0x10@perf.dll+0x1") != std::string::npos,
          "perf: priority fault event retained alongside perf lines");
    auto array_len = [&pjson](const char* key) {
      const std::string pat = std::string("\"") + key + "\":[";
      const size_t b = pjson.find(pat);
      if (b == std::string::npos) return size_t(999);
      const size_t e = pjson.find(']', b);
      if (e == std::string::npos || e == b + pat.size()) return size_t(0);
      // Count quoted elements, not commas: perf lines contain commas
      // inside their strings ("perf:ft=n=100,avg10=...").
      size_t n = 1;
      for (size_t i = b + pat.size(); i + 2 < e; ++i)
        if (pjson[i] == '"' && pjson[i + 1] == ',' && pjson[i + 2] == '"') ++n;
      return n;
    };
    CHECK(array_len("progress") <= 16 && array_len("last_events") <= 10,
          "perf: progress/last_events caps hold with perf merged");
    CHECK(pjson.find("\"perf_phases\"") == std::string::npos &&
              pjson.find("\"perf_frame") == std::string::npos,
          "perf: no new top-level keys (allowlist-safe)");

    // Present hook sets first-present; C hooks feed the same counters;
    // a new session resets everything.
    longan::telemetry_begin_session("PerfGame2", "perf2.exe");
    CHECK(longan::telemetry_perf_summary().empty(),
          "perf: new session resets counters");
    trt_telemetry_perf_present();
    trt_telemetry_perf_io(0, 10240, 5000);
    trt_telemetry_perf_shader(7000, 1);
    trt_telemetry_perf_shader_cache(1);
    const auto perf2 = longan::telemetry_perf_summary();
    bool fp_set = false, io_seen = false, sh_seen = false;
    for (const auto& line : perf2) {
      if (line.rfind("perf:ph=", 0) == 0 &&
          line.find(",fp:-") == std::string::npos) fp_set = true;
      if (line == "perf:io=r=1,rbk=10,w=0,wbk=0,ms=5,mx=5") io_seen = true;
      if (line == "perf:sh=c=1,ms=7,mx=7,hit=1,miss=0,fail=0") sh_seen = true;
    }
    CHECK(fp_set, "perf: present hook stamps first-present phase");
    CHECK(io_seen && sh_seen, "perf: C hooks feed IO/shader counters");
  }

  // Funnel (Slice 3): stage serialization, always-emit counters,
  // sustained boundary, saturation, opt-in, clean vs nonzero exit.
  {
    auto funnel_last_json = [&]() {
      const auto files = longan::telemetry_queue_files(local_state);
      return files.empty() ? std::string() : slurp(files.back());
    };
    auto funnel_launch = [&](longan::launch_outcome outcome, uint32_t code) {
      longan::telemetry_purge_queue(local_state);
      longan::telemetry_launch_input li;
      li.game = "FunnelGame";
      li.exe = "funnel.exe";
      li.phase = longan::launch_phase::native_entry;
      li.outcome = outcome;
      li.code = code;
      CHECK(longan::telemetry_record_launch(local_state, true, li),
            "funnel: launch queued");
      return funnel_last_json();
    };

    // Measured-zero: session begun, nothing happened, nonzero exit.
    longan::telemetry_begin_session("FunnelGame", "funnel.exe");
    std::string json = funnel_launch(longan::launch_outcome::guest_exit, 1);
    CHECK(json.find("\"funnel_stage\":\"process_start\"") != std::string::npos,
          "funnel: initial stage is process_start");
    CHECK(json.find("\"input_count\":0") != std::string::npos &&
              json.find("\"audio_started\":0") != std::string::npos &&
              json.find("\"save_count\":0") != std::string::npos,
          "funnel: zero counters always emitted");
    CHECK(json.find("stage_input_ms") == std::string::npos &&
              json.find("stage_audio_ms") == std::string::npos &&
              json.find("stage_save_ms") == std::string::npos &&
              json.find("stage_window_ms") == std::string::npos,
          "funnel: unreached stage timestamps absent");
    CHECK(json.find("\"label\"") == std::string::npos,
          "funnel: label reserved, not emitted");

    // Full funnel, first-mark-wins, generated present excluded.
    longan::telemetry_begin_session("FunnelGame", "funnel.exe");
    longan::telemetry_perf_mark_phase_ms(longan::perf_phase::load, 100);
    longan::telemetry_funnel_mark_ms(longan::funnel_stage::window, 200);
    longan::telemetry_funnel_mark_ms(longan::funnel_stage::window, 999);
    longan::telemetry_funnel_present_ms(true, 250);   // generated: no count
    longan::telemetry_funnel_present_ms(false, 300);  // first real present
    longan::telemetry_funnel_input_ms(400);
    longan::telemetry_funnel_input_ms(450);
    longan::telemetry_funnel_mark_ms(longan::funnel_stage::audio, 500);
    longan::telemetry_funnel_save_ms(600);
    longan::telemetry_funnel_save_ms(650);
    json = funnel_launch(longan::launch_outcome::returned, 0);
    CHECK(json.find("\"funnel_stage\":\"clean_exit\"") != std::string::npos,
          "funnel: clean exit is furthest stage");
    CHECK(json.find("\"stage_window_ms\":200") != std::string::npos,
          "funnel: first mark wins (window)");
    CHECK(json.find("\"stage_input_ms\":400") != std::string::npos &&
              json.find("\"stage_audio_ms\":500") != std::string::npos &&
              json.find("\"stage_save_ms\":600") != std::string::npos,
          "funnel: stage timestamps serialized");
    CHECK(json.find("\"input_count\":2") != std::string::npos &&
              json.find("\"audio_started\":1") != std::string::npos &&
              json.find("\"save_count\":2") != std::string::npos,
          "funnel: counters serialized");
    CHECK(json.find("stage_loader_ms") == std::string::npos &&
              json.find("stage_first_present_ms") == std::string::npos &&
              json.find("stage_clean_exit_ms") == std::string::npos,
          "funnel: no invented keys outside the allowlist");
    const auto prog = longan::telemetry_session_progress();
    auto has_ms = [&](const char* m) {
      for (const auto& p : prog) if (p == m) return true;
      return false;
    };
    CHECK(has_ms("window") && has_ms("input") && has_ms("audio") &&
              has_ms("save") && has_ms("clean_exit"),
          "funnel: progress milestones emitted");

    // Sustained boundary: 299 real + generated flood = no; 300th before
    // 10 s span = not yet; span reaching 10 s = sustained, marked once.
    longan::telemetry_begin_session("FunnelGame", "funnel.exe");
    longan::telemetry_funnel_present_ms(false, 0);
    for (int i = 0; i < 298; ++i)
      longan::telemetry_funnel_present_ms(false, 5000);
    for (int i = 0; i < 500; ++i)
      longan::telemetry_funnel_present_ms(true, 20000);  // generated flood
    json = funnel_launch(longan::launch_outcome::guest_exit, 1);
    CHECK(json.find("stage_sustained_ms") == std::string::npos &&
              json.find("\"funnel_stage\":\"first_present\"") !=
                  std::string::npos,
          "funnel: 299 real presents (+generated) is not sustained");
    longan::telemetry_funnel_present_ms(false, 5000);  // 300th, span 5 s
    json = funnel_launch(longan::launch_outcome::guest_exit, 1);
    CHECK(json.find("stage_sustained_ms") == std::string::npos,
          "funnel: 300 presents inside 10 s is not yet sustained");
    longan::telemetry_funnel_present_ms(false, 10000);  // span reaches 10 s
    longan::telemetry_funnel_present_ms(false, 11000);
    json = funnel_launch(longan::launch_outcome::guest_exit, 1);
    CHECK(json.find("\"stage_sustained_ms\":10000") != std::string::npos &&
              json.find("\"funnel_stage\":\"sustained\"") !=
                  std::string::npos,
          "funnel: sustained at 10 s span, first mark wins");

    // Saturation caps + record size.
    longan::telemetry_begin_session("FunnelGame", "funnel.exe");
    for (uint32_t i = 0; i < longan::k_telemetry_funnel_input_cap + 5; ++i)
      longan::telemetry_funnel_input_ms(100);
    for (uint32_t i = 0; i < longan::k_telemetry_funnel_save_cap + 5; ++i)
      longan::telemetry_funnel_save_ms(200);
    json = funnel_launch(longan::launch_outcome::guest_exit, 1);
    CHECK(json.find("\"input_count\":10000") != std::string::npos &&
              json.find("\"save_count\":1000") != std::string::npos,
          "funnel: counters saturate at caps");
    CHECK(json.size() <= longan::k_telemetry_max_record_bytes,
          "funnel: record within 16 KB cap");

    // Crash record carries funnel reached; nonzero exit keeps stage.
    longan::telemetry_begin_session("FunnelGame", "funnel.exe");
    trt_telemetry_funnel_window();
    longan::telemetry_funnel_input_ms(123);
    longan::telemetry_purge_queue(local_state);
    longan::telemetry_crash_input ci;
    ci.game = "FunnelGame";
    ci.exe = "funnel.exe";
    ci.fault_code = 0xc0000005u;
    ci.phase = longan::launch_phase::native_entry;
    CHECK(longan::telemetry_record_crash(local_state, true, ci),
          "funnel: crash queued");
    json = funnel_last_json();
    CHECK(json.find("\"funnel_stage\":\"input\"") != std::string::npos &&
              json.find("\"stage_input_ms\":123") != std::string::npos &&
              json.find("stage_window_ms") != std::string::npos,
          "funnel: crash record carries stage reached");
    json = funnel_launch(longan::launch_outcome::guest_exit, 127);
    CHECK(json.find("\"funnel_stage\":\"input\"") != std::string::npos &&
              json.find("clean_exit") == std::string::npos,
          "funnel: nonzero exit keeps prior stage, no clean_exit");

    // Render completeness (Slice 4): per-backend breakdown serialized
    // with the funnel schema; presents = real total (sum), generated
    // apart, res from the last sized present, presents_gdi absent.
    trt_gpu_reset_render_stats();
    longan::telemetry_begin_session("RenderGame", "render.exe");
    trt_telemetry_note_present_backend(2, 0, 1280, 720);   // d3d9 x2
    trt_telemetry_note_present_backend(2, 0, 1280, 720);
    trt_telemetry_note_present_backend(5, 0, 1920, 1080);  // vk
    trt_telemetry_note_present_backend(4, 0, 640, 480);    // ddraw
    trt_telemetry_note_present_backend(6, (int)0x887A0005, 0, 0);  // failed gl
    json = funnel_launch(longan::launch_outcome::guest_exit, 1);
    CHECK(json.find("\"presents\":4") != std::string::npos &&
              json.find("\"presents_d3d11\":0") != std::string::npos &&
              json.find("\"presents_d3d9\":2") != std::string::npos &&
              json.find("\"presents_vk\":1") != std::string::npos &&
              json.find("\"presents_ddraw\":1") != std::string::npos &&
              json.find("\"presents_gl\":0") != std::string::npos &&
              json.find("\"presents_d3d12\":0") != std::string::npos &&
              json.find("\"presents_d3d8\":0") != std::string::npos &&
              json.find("\"presents_generated\":0") != std::string::npos,
          "render: breakdown serialized, presents is the real total");
    CHECK(json.find("\"res_w\":640") != std::string::npos &&
              json.find("\"res_h\":480") != std::string::npos,
          "render: res_w/res_h from last sized present");
    CHECK(json.find("presents_gdi") == std::string::npos,
          "render: presents_gdi absent (not measured, not zero)");
    CHECK(json.find("\"funnel_stage\":\"first_present\"") !=
              std::string::npos,
          "render: non-DXGI present reaches first_present funnel stage");
    trt_gpu_reset_render_stats();

    // Hang heartbeat (Slice 5): always emitted once a session began,
    // hung=1 only at >=60 s no progress, clean exit hung=0, crash
    // carries the latch, caps enforced, watchdog opt-in only.
    {
      // Measured, short stretches: hung=0, longest stretch reported.
      longan::telemetry_begin_session("HangGame", "hang.exe");
      longan::telemetry_funnel_present_ms(false, 0);
      longan::telemetry_funnel_input_ms(5000);
      longan::telemetry_heartbeat_tick_ms(10000);
      json = funnel_launch(longan::launch_outcome::guest_exit, 1);
      CHECK(json.find("\"hung\":0") != std::string::npos &&
                json.find("\"no_progress_secs\":5") != std::string::npos &&
                json.find("\"heartbeat_stale_secs\":0") !=
                    std::string::npos,
            "heartbeat: measured-zero hung, longest stretch, stale 0");

      // Boundary: 59,999 ms is not hung; generated presents are not
      // progress and do not reset the stretch.
      longan::telemetry_begin_session("HangGame", "hang.exe");
      longan::telemetry_funnel_present_ms(false, 0);
      longan::telemetry_funnel_present_ms(true, 30000);  // generated
      longan::telemetry_heartbeat_tick_ms(59999);
      json = funnel_launch(longan::launch_outcome::guest_exit, 1);
      CHECK(json.find("\"hung\":0") != std::string::npos &&
                json.find("\"no_progress_secs\":59") != std::string::npos,
            "heartbeat: 59999 ms no progress is not hung");

      // Boundary: exactly 60,000 ms is hung.
      longan::telemetry_begin_session("HangGame", "hang.exe");
      longan::telemetry_funnel_present_ms(false, 0);
      longan::telemetry_heartbeat_tick_ms(60000);
      json = funnel_launch(longan::launch_outcome::guest_exit, 1);
      CHECK(json.find("\"hung\":1") != std::string::npos &&
                json.find("\"no_progress_secs\":60") != std::string::npos,
            "heartbeat: 60000 ms no progress is hung");

      // Progress before the threshold resets the open stretch.
      longan::telemetry_begin_session("HangGame", "hang.exe");
      longan::telemetry_funnel_present_ms(false, 0);
      longan::telemetry_funnel_input_ms(59000);
      longan::telemetry_heartbeat_tick_ms(118000);
      json = funnel_launch(longan::launch_outcome::guest_exit, 1);
      CHECK(json.find("\"hung\":0") != std::string::npos &&
                json.find("\"no_progress_secs\":59") != std::string::npos,
            "heartbeat: input progress resets the stretch");

      // A hang that later recovers stays latched on a non-clean exit,
      // with the longest stretch preserved.
      longan::telemetry_begin_session("HangGame", "hang.exe");
      longan::telemetry_funnel_present_ms(false, 0);
      longan::telemetry_heartbeat_tick_ms(70000);
      longan::telemetry_funnel_input_ms(70000);
      longan::telemetry_funnel_present_ms(false, 71000);
      json = funnel_launch(longan::launch_outcome::guest_exit, 1);
      CHECK(json.find("\"hung\":1") != std::string::npos &&
                json.find("\"no_progress_secs\":70") != std::string::npos,
            "heartbeat: recovered hang latched, longest kept");

      // Clean exit is never hung, even after a >=60 s stretch;
      // no_progress_secs still reports the stretch truthfully.
      longan::telemetry_begin_session("HangGame", "hang.exe");
      longan::telemetry_funnel_present_ms(false, 0);
      longan::telemetry_heartbeat_tick_ms(70000);
      json = funnel_launch(longan::launch_outcome::returned, 0);
      CHECK(json.find("\"hung\":0") != std::string::npos &&
                json.find("\"no_progress_secs\":70") != std::string::npos &&
                json.find("\"funnel_stage\":\"clean_exit\"") !=
                    std::string::npos,
            "heartbeat: clean exit hung=0, stretch still reported");

      // Crash record carries the hung latch.
      longan::telemetry_begin_session("HangGame", "hang.exe");
      longan::telemetry_funnel_present_ms(false, 0);
      longan::telemetry_heartbeat_tick_ms(60000);
      longan::telemetry_purge_queue(local_state);
      longan::telemetry_crash_input hci;
      hci.game = "HangGame";
      hci.exe = "hang.exe";
      hci.fault_code = 0xc0000005u;
      hci.phase = longan::launch_phase::native_entry;
      CHECK(longan::telemetry_record_crash(local_state, true, hci),
            "heartbeat: crash queued");
      json = funnel_last_json();
      CHECK(json.find("\"hung\":1") != std::string::npos &&
                json.find("\"no_progress_secs\":60") != std::string::npos &&
                json.find("\"heartbeat_stale_secs\":0") !=
                    std::string::npos,
            "heartbeat: crash record carries hung");

      // Cap: no_progress_secs saturates at 86400 (ingest cap).
      longan::telemetry_begin_session("HangGame", "hang.exe");
      longan::telemetry_funnel_present_ms(false, 0);
      longan::telemetry_heartbeat_tick_ms(90000000);
      json = funnel_launch(longan::launch_outcome::guest_exit, 1);
      CHECK(json.find("\"hung\":1") != std::string::npos &&
                json.find("\"no_progress_secs\":86400") !=
                    std::string::npos,
            "heartbeat: no_progress_secs capped at 86400");

      // Watchdog thread is opt-in only.
      longan::host_settings hs;
      hs.crash_report = true;
      CHECK(longan::settings_store(hs, local_state),
            "heartbeat: enable crash_report for watchdog test");
      longan::telemetry_begin_session("HangGame", "hang.exe");
      CHECK(longan::telemetry_heartbeat_watchdog_running(),
            "heartbeat: watchdog runs when opted in");
      hs.crash_report = false;
      CHECK(longan::settings_store(hs, local_state),
            "heartbeat: disable crash_report after watchdog test");
      longan::telemetry_begin_session("HangGame", "hang.exe");
      CHECK(!longan::telemetry_heartbeat_watchdog_running(),
            "heartbeat: no watchdog when opted out");
    }

    // Opt-in off: nothing queued even with funnel marks.
    longan::telemetry_begin_session("FunnelGame", "funnel.exe");
    longan::telemetry_funnel_input_ms(10);
    longan::telemetry_launch_input li;
    li.game = "FunnelGame";
    li.exe = "funnel.exe";
    li.phase = longan::launch_phase::native_entry;
    li.outcome = longan::launch_outcome::returned;
    li.code = 0;
    CHECK(!longan::telemetry_record_launch(local_state, false, li) &&
              longan::telemetry_queue_count(local_state) == 0,
          "funnel: opt-in off queues nothing");
  }

  system((std::string("rm -rf ") + root_tmpl).c_str());
  printf("%s: %d checks, %d failed\n",
         g_failures ? "RESULT: FAIL" : "RESULT: ALL PASS", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
