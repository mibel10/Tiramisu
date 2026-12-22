// tiramisu/src/host/telemetry.h
// Opt-in anonymous crash and launch telemetry for Tiramisu.
// Hard privacy gate: when crash_report is OFF, writes nothing, queues
// nothing, sends nothing, and purges any previously queued records.
#ifndef TIRAMISU_HOST_TELEMETRY_H
#define TIRAMISU_HOST_TELEMETRY_H

#include "console_detect.h"
#include "crash_report.h"
#include "settings.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace longan {

inline constexpr size_t k_telemetry_max_record_bytes = 16384;
inline constexpr size_t k_telemetry_max_queue_files = 50;
inline constexpr int k_telemetry_max_uploads_per_startup = 20;
inline constexpr size_t k_telemetry_max_missing_apis = 64;
inline constexpr size_t k_telemetry_max_missing_imports = 48;
inline constexpr size_t k_telemetry_max_failed_loads = 16;
inline constexpr size_t k_telemetry_max_gfx_errors = 24;
inline constexpr size_t k_telemetry_max_progress = 16;
inline constexpr size_t k_telemetry_max_last_events = 10;
inline constexpr size_t k_telemetry_max_exc_seen = 12;
inline constexpr size_t k_telemetry_max_loaded_modules = 48;
inline constexpr size_t k_telemetry_max_exit_gpa = 32;  // e127log: failed GPA/load/delay ring tail
inline constexpr size_t k_telemetry_max_backtrace = 16;
inline constexpr size_t k_telemetry_max_settings_bytes = 512;

struct missing_api_hit {
  std::string name;
  uint32_t count = 0;
};

struct telemetry_crash_input {
  std::string game;
  std::string exe;
  uint32_t fault_code = 0;
  launch_phase phase = launch_phase::none;
  std::string fault_module;
  std::string fault_offset;
  std::string fault_addr;  // raw exception address, hex (never dereferenced)
  std::string fault_access;  // AV access "r|w|x:0xADDR[@mod+0xoff]" (ExceptionInformation[1])
  std::string fault_regs;    // faulting-thread GPRs "rip=.. rsp=.. ..." hex
  uint32_t thread_id = 0;
  std::string fault_thread;  // "guest" | "worker" | "host"
  std::string engine;
  std::string settings;  // empty = snapshot live host_settings at record time
  std::vector<std::string> backtrace;  // up to 16 "Module.dll+0xOFFSET" frames
  std::string app_version;
  std::string console_family;
  int os_build = 0;
  int64_t session_secs = -1;  // <0 = elapsed whole seconds since begin_session
  int64_t app_mem_mb = -1;    // <0 = read host working-set counter at record time
  int64_t ts = 0;  // 0 = current wall time
};

struct telemetry_launch_input {
  std::string game;
  std::string exe;
  launch_phase phase = launch_phase::none;
  launch_outcome outcome = launch_outcome::none;
  uint32_t code = 0;
  std::string fault_module;
  std::string fault_offset;
  std::string fault_addr;  // raw exception address, hex (never dereferenced)
  std::string fault_access;  // AV access "r|w|x:0xADDR[@mod+0xoff]" (ExceptionInformation[1])
  std::string fault_regs;    // faulting-thread GPRs, launch record ("rip=.. rsp=.. ...")
  uint32_t thread_id = 0;
  std::string fault_thread;  // "guest" | "worker" | "host"
  std::string exit_caller;   // for guest_exit: who called ExitProcess, resolved
  std::vector<std::string> backtrace;  // optional fault/exit caller chain
  std::string engine;
  std::string settings;  // empty = snapshot live host_settings at record time
  std::string app_version;
  std::string console_family;
  int os_build = 0;
  int64_t session_secs = -1;  // <0 = elapsed whole seconds since begin_session
  int64_t app_mem_mb = -1;    // <0 = read host working-set counter at record time
  int64_t ts = 0;  // 0 = current wall time
};

// Assembles the endpoint URL from separate fragments at runtime.
std::string telemetry_endpoint_url();

inline constexpr size_t k_feedback_max_characters = 600;

enum class feedback_kind { feature, bug };
enum class feedback_status { idle, sending, sent, rejected, unavailable };

struct feedback_input {
  feedback_kind kind = feedback_kind::feature;
  std::string message;
  std::string game;
  std::string launch_id;  // Optional reference to an opt-in telemetry record.
  std::string launch_result;
};

// Manual feedback uses a separate collection on the same service. A Send
// action authorizes this one upload independently of automatic crash reports.
std::string telemetry_feedback_json(const feedback_input& input, const std::string& id,
                                    const std::string& version, const std::string& console);
bool telemetry_send_feedback_async(const feedback_input& input, std::string& id);
feedback_status telemetry_take_feedback_status();
std::string telemetry_session_report_id();

// Directory and file paths under LocalState.
std::string telemetry_dir(const std::string& local_state);
std::string telemetry_queue_dir(const std::string& local_state);
std::string telemetry_anon_id_path(const std::string& local_state);

// Maps console detection generation to the telemetry model string:
// "one" | "one_s" | "one_x" | "series_s" | "series_x" | "unknown".
const char* telemetry_console_family(xbox_console_generation gen);

// Enum name helpers for launch_phase and launch_outcome.
const char* telemetry_phase_name(launch_phase phase);
const char* telemetry_outcome_name(launch_outcome outcome);

// Runtime host version & console OS build helpers.
std::string telemetry_app_version();
int telemetry_os_build();

// Leaf filename helper (strips any directory/drive prefix).
std::string telemetry_leaf_name(const std::string& path);

// Per-game session lifecycle & missing-API / failure census.
void telemetry_begin_session(const std::string& game, const std::string& exe);
void telemetry_set_session_exe(const std::string& exe);
void telemetry_set_session_engine(const std::string& engine);
std::string telemetry_session_game();
std::string telemetry_session_exe();
std::string telemetry_session_engine();
int64_t telemetry_session_elapsed_secs();
uint32_t telemetry_session_launches();
std::string telemetry_settings_snapshot(const host_settings& s);
void telemetry_observe_log(const char* line);
void telemetry_record_missing_api(const std::string& name);
void telemetry_record_missing_import(const std::string& name);
void telemetry_record_failed_load(const std::string& module_name);
void telemetry_record_gfx_error(const std::string& error);
void telemetry_record_gfx_counted_error(const std::string& key);
// Detection completeness: how far the guest got (ordered milestones),
// what it was doing last (short event ring), which exceptions it raised
// and survived, and the session's peak memory. All anonymous, no paths.
void telemetry_mark_progress(const std::string& milestone);
void telemetry_note_x86_stop(int status, uint32_t guest_eip);
void telemetry_note_event(const std::string& tag);
void telemetry_record_exception(uint32_t code);
std::vector<std::string> telemetry_session_progress(
    size_t max_items = k_telemetry_max_progress);
std::vector<std::string> telemetry_session_last_events(
    size_t max_items = k_telemetry_max_last_events);
std::vector<std::string> telemetry_session_exc_seen(
    size_t max_items = k_telemetry_max_exc_seen);
uint64_t telemetry_session_peak_mem_mb();
void telemetry_record_guard_hit(const std::string& hit);
std::string telemetry_session_guard_hit();
std::vector<missing_api_hit> telemetry_session_missing_apis(
    size_t max_items = k_telemetry_max_missing_apis);
std::vector<std::string> telemetry_session_missing_imports(
    size_t max_items = k_telemetry_max_missing_imports);
std::vector<std::string> telemetry_session_failed_loads(
    size_t max_items = k_telemetry_max_failed_loads);
std::vector<std::string> telemetry_session_gfx_errors(
    size_t max_items = k_telemetry_max_gfx_errors);
// e127log: last failed GetProcAddress resolutions before the exit.
std::vector<std::string> telemetry_session_exit_gpa();

// Perf instrumentation (2026-12-22, input/display+perf audit fix #1):
// launch phase timestamps, guest frame-time histogram, shader-compile and
// file-IO counters for the current session. Hot paths (present/IO/shader)
// update atomics only -- no session mutex. The summary rides the existing
// allowlisted progress/last_events string arrays as short "perf:..." lines
// (<=72 chars each, the server per-event cap), so NO new top-level record
// keys are introduced and no ingest allowlist change is needed. If these
// are ever promoted to top-level keys (e.g. perf_phases/perf_frame_ms),
// coordinate the ingest allowlist first, exactly as fault_access/fault_regs
// still require (see FIELD CONTRACT in telemetry.cpp).
enum class perf_phase { load, synthesize, first_present };
// First mark wins; timestamps are ms since telemetry_begin_session.
// load = guest PE mapped (native) / managed runtime starting;
// synthesize = launch profile synthesized; first_present = first
// successful guest present (also set by telemetry_perf_present).
void telemetry_perf_mark_phase(perf_phase phase);
// Explicit-ms variant: deterministic test seam, same first-wins rule.
void telemetry_perf_mark_phase_ms(perf_phase phase, int64_t ms);
void telemetry_perf_present();
void telemetry_perf_frame_us(uint64_t frame_us);  // one frame-time sample
void telemetry_perf_shader_compile(uint64_t duration_us, bool ok);
void telemetry_perf_shader_cache(bool hit);
void telemetry_perf_io(bool write, uint64_t bytes, uint64_t duration_us);
// 0-5 "perf:..." lines; empty when the session recorded no perf data.
std::vector<std::string> telemetry_perf_summary();

// Guest funnel (2026-12-22, telemetry Slice 3): furthest boot/play stage
// reached, stage timestamps (ms since telemetry_begin_session,
// first-mark-wins), and saturating activity counters. Counts/timestamps/
// labels only -- never input contents, save filenames, window titles, or
// frame/audio content. Fields ride the existing crash_report opt-in gate
// (records are only assembled/queued when opted in). A record assembled
// with no session begun carries NO funnel keys (old schema), so absence
// keeps meaning "not measured"; once a session begins the counters are
// always emitted (0 = measured, none happened), which is what separates
// measured-no from not-measurable downstream. Stage timing for
// loader_done/first_present/clean_exit has no reserved top-level key and
// rides perf:ph / session_secs; funnel_stage still records reach.
// Sustained = >=300 REAL counted presents spanning >=10 s from the first
// real present; frame-gen generated presents are excluded (the bridge
// tags them, see record_present in bridge_d3d.cpp). Since Slice 4 the
// present funnel covers every graphics path (DXGI D3D11/D3D10/D3D12,
// FNA, D3D9, D3D8, DDraw, Vulkan, OpenGL -- layering analysis in
// src/trt/telemetry_present.h; GDI parked, no path to screen), and the
// record carries the per-backend breakdown + presents_generated +
// res_w/res_h alongside the funnel keys. `presents` is the real total
// (sum of the breakdown, generated excluded).
enum class funnel_stage {
  process_start = 0,
  loader_done,
  window,
  first_present,
  sustained,
  input,
  audio,
  save,
  clean_exit,
};
inline constexpr uint32_t k_telemetry_funnel_input_cap = 10000;
inline constexpr uint32_t k_telemetry_funnel_save_cap = 1000;
inline constexpr uint64_t k_telemetry_funnel_sustained_presents = 300;
inline constexpr int64_t k_telemetry_funnel_sustained_span_ms = 10000;
// First mark wins. Marks before telemetry_begin_session are ignored.
void telemetry_funnel_mark(funnel_stage stage);
void telemetry_funnel_mark_ms(funnel_stage stage, int64_t ms);  // test seam
// One successful counted present; generated=true (frame-gen) never counts
// toward first_present/sustained.
void telemetry_funnel_present(bool generated);
void telemetry_funnel_present_ms(bool generated, int64_t ms);  // test seam
// One guest input read that returned real activity (idle polls excluded
// by the callers); saturating counter + first-input stage mark.
void telemetry_funnel_input();
void telemetry_funnel_input_ms(int64_t ms);  // test seam
// First non-silent audio buffer submitted to the host sink.
void telemetry_funnel_audio();
bool telemetry_funnel_audio_started();
// One guest write under a save/profile directory (no filename recorded).
void telemetry_funnel_save();
void telemetry_funnel_save_ms(int64_t ms);  // test seam

// Hang heartbeat (2026-12-22, telemetry Slice 5): longest stretch with
// no guest progress (real present / real input / funnel stage mark;
// frame-gen generated presents and clean_exit are NOT progress) while
// the session is alive. Once a session began, every launch/crash record
// always emits the reserved ingest keys hung (0/1), no_progress_secs
// (longest stretch, whole secs, cap 86400) and heartbeat_stale_secs
// (0 on a concluded record; >0 is reserved for next-launch
// reconstruction of an unconcluded session, which is NOT implemented
// here -- no heartbeat state is persisted, so a host death that never
// concludes still leaves no record). hung=1 only when a no-progress
// stretch reaches >=60 s while alive (latched by the watchdog tick or
// closed by later progress); a clean exit (returned/guest_exit code 0)
// always reports hung=0, with no_progress_secs still telling the truth
// about the longest stretch. No-session records carry none of the keys
// (not measured). The watchdog thread runs ONLY when crash_report
// opt-in is on at begin_session (and stops if it is turned off, the
// session concludes, or a new session begins); the in-memory progress
// timestamps themselves are counts/times only, like the funnel, and
// records still queue only under the existing opt-in gate.
inline constexpr int64_t k_telemetry_hang_threshold_ms = 60000;
inline constexpr int64_t k_telemetry_heartbeat_cap_secs = 86400;
// Watchdog tick at ms since begin_session: latches longest stretch /
// hung for the current open stretch. Also the deterministic test seam.
void telemetry_heartbeat_tick_ms(int64_t ms);
// True while a watchdog thread is running for the current session.
bool telemetry_heartbeat_watchdog_running();

// Random per-install UUID v4 at LocalState\telemetry\anon_id.txt.
// Returns empty when opted_in is false or local_state is empty.
std::string telemetry_get_or_create_anon_id(const std::string& local_state,
                                            bool opted_in);

// Deletes all queued .json records under LocalState\telemetry\queue\.
int telemetry_purge_queue(const std::string& local_state);

// Queue inspection helpers (used by offline tests).
int telemetry_queue_count(const std::string& local_state);
std::vector<std::string> telemetry_queue_files(const std::string& local_state);

// Serializes and queues one crash or launch record (<= 16KB, <= 50 queued).
// When opted_in is false, purges any queued records and writes nothing.
bool telemetry_record_crash(const std::string& local_state, bool opted_in,
                            const telemetry_crash_input& in);
bool telemetry_record_launch(const std::string& local_state, bool opted_in,
                             const telemetry_launch_input& in);

// Uploads up to max_uploads queued .json files in chronological order.
// Returns number of files uploaded and deleted. Stops on first failure.
// When opted_in is false, purges the queue and returns 0.
using telemetry_post_fn =
    std::function<bool(const std::string& url, const std::string& json_body)>;
int telemetry_flush_queue(const std::string& local_state, bool opted_in,
                          int max_uploads = k_telemetry_max_uploads_per_startup,
                          const telemetry_post_fn& post_fn = nullptr);

// Spawns a detached background upload thread on startup (if crash_report is
// enabled; purges queue if disabled).
void telemetry_start_upload_async(const std::string& local_state);

}  // namespace longan

// C linkage hooks consumed via weak symbols from src/trt bridges.
extern "C" {
void trt_telemetry_gfx_error(const char* err);
void trt_telemetry_gfx_shader_fail(void);
void trt_telemetry_progress(const char* name);
void trt_telemetry_exception(uint32_t code);
void trt_telemetry_guard(const char* validator, uint64_t handle);
void trt_telemetry_perf_present(void);
void trt_telemetry_perf_io(int write, uint64_t bytes, uint64_t duration_us);
void trt_telemetry_perf_shader(uint64_t duration_us, int ok);
void trt_telemetry_perf_shader_cache(int hit);
void trt_telemetry_funnel_window(void);
void trt_telemetry_funnel_present(int generated);
void trt_telemetry_funnel_input(void);
void trt_telemetry_funnel_audio(void);
int trt_telemetry_funnel_audio_started(void);
void trt_telemetry_funnel_save(void);
}

#endif
