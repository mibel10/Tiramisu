// tiramisu/src/host/launch_verdict.h
// The pre-launch half of the verdict: will this game boot?
//
// The runtime answers that from the title's own metadata and import tables
// (trt_engine_launch_preflight over the synthesized profile) and writes the
// answer into <game_dir>/.tiramisu/profile.json ("preflight"). The library
// scan runs that check for every scannable game before its first launch
// (launch_verdict_scan), and launch re-runs it with the provisioned profile,
// so the shelf can give a real verdict before the user presses Play — in
// plain words, not blocker codes.
//
// The user-facing verdict is one of SUPPORTED / PROBABLY SUPPORTED /
// NOT SUPPORTED, always with a plain-words reason:
//   SUPPORTED          — booted clean on this console before (proof, not a
//                        prediction);
//   PROBABLY SUPPORTED — the check found no known blocker, but it has not
//                        booted here yet; the first launch is the proof;
//   NOT SUPPORTED      — the check found a named blocker.
// `unknown` survives only where no scan could run at all (disc image, broker
// title, host not ready to judge); it is never dressed up as a guess.
//
// Warn-only: the badge never blocks a launch. No UI here: ui.cpp draws the
// badge, dashboard_shelf.cpp reads the record once per selection.
#ifndef TIRAMISU_HOST_LAUNCH_VERDICT_H
#define TIRAMISU_HOST_LAUNCH_VERDICT_H

#include <cstdint>
#include <string>

struct trt_engine_profile;
struct trt_host_caps;

namespace longan {

// What the stored preflight check found. Internal state; the shelf shows
// launch_verdict_label, not this.
enum class launch_verdict_state { unknown = 0, should_boot = 1, may_not_boot = 2 };

// The verdict the user sees (see the file comment for what each may claim).
enum class launch_verdict_label {
  unknown = 0,
  supported = 1,
  probably_supported = 2,
  not_supported = 3
};

// What a stored verdict was judged against (profile.json "preflight.stamp").
// A verdict whose stamp no longer matches the exe on disk, the running
// Tiramisu build, the needs-feed generation, or the detector version is
// stale: the library scan expires it and rescans instead of showing it.
struct launch_verdict_stamp {
  bool present = false;
  std::string exe;        // main exe, relative to the game dir
  uint64_t exe_size = 0;
  int64_t exe_mtime = 0;  // filesystem clock ticks, as stamped
  std::string build;      // Tiramisu build version that judged it
  std::string feed;       // needs-feed generation ("baked" or feed hash)
  unsigned detector = 0;  // trt_verdict_detector_version at stamp time
};

struct launch_verdict {
  launch_verdict_state state = launch_verdict_state::unknown;
  unsigned blockers = 0;  // OR of trt_preflight_blocker, from profile.json
  launch_verdict_stamp stamp;
  std::string reason;     // plain words for the first blocker; empty if none
  // The named preflight line (the specific missing piece), e.g.
  // "game-needs database: no provider candidates for required runtimes
  // (d3dx9_41.dll)". Empty when the preflight wrote no lines. The "name: "
  // prefix is stripped; the reason already says which blocker it is.
  std::string detail;
};

// What the shelf knows about this game's own history, read once per
// selection from launch_failure.txt (LocalState). Kept separate from
// launch_failure so this module stays UI-free and the decision stays pure.
struct launch_verdict_history {
  bool same_game_failed = false;  // launch_failure.txt names this game, state failed
  uint32_t last_code = 0;         // the code it failed with (0 when none)
  bool ran_clean_before = false;  // this game booted clean on this console before
};

// Map the stored check plus history onto the user-facing verdict. A clean
// run outranks a stale blocker (the game demonstrably boots); a named
// blocker with no clean run is NOT SUPPORTED; no blocker and no clean run
// is only PROBABLY SUPPORTED — a scan is not boot proof.
launch_verdict_label launch_verdict_label_of(launch_verdict_state state,
                                             bool ran_clean_before);

// "supported" | "probably_supported" | "not_supported" | "unknown" — the
// machine name for the label, for the dashboard JSON (the page colours the
// pill from it).
const char* launch_verdict_label_name(launch_verdict_label label);

// One-line plain-words reason for the selected game, from real data only.
// Always non-empty: every verdict the shelf shows carries its reason.
// Priority:
//   1. the named preflight line (the specific missing piece), when the
//      verdict is NOT SUPPORTED;
//   2. this game's own crash history, when it failed before;
//   3. the honest generic line for the label (clean run / no known blocker
//      yet / not checked).
// Never invents a reason.
std::string launch_verdict_why(const launch_verdict& verdict,
                               const launch_verdict_history& history);

// Plain words for one trt_preflight_blocker flag ("uses anti-cheat the console
// can't run"). nullptr when this build has no words for the flag.
const char* launch_verdict_flag_words(unsigned flag);

// The first blocker in bit order, in plain words. Empty when `blockers` is 0.
std::string launch_verdict_reason(unsigned blockers);

// Read <game_dir>/.tiramisu/profile.json and fill the stored verdict.
// Returns false, leaving *out unknown, when the file is missing or carries no
// "preflight" verdict (a game that was never checked).
bool launch_verdict_read(const std::string& game_dir, launch_verdict* out);

// Whether a stored verdict's stamp still describes reality: same exe
// (size+mtime under `game_dir`), same Tiramisu `build`, same needs-feed
// `feed` generation, same detector version. False when there is no stamp
// (verdicts stored before stamping expire on first sight) or anything
// moved — the caller rescans rather than trusting the badge.
bool launch_verdict_stamp_current(const launch_verdict& verdict,
                                  const std::string& game_dir,
                                  const std::string& build,
                                  const std::string& feed);

// "should_boot" | "may_not_boot" | "unknown" — the machine name for the
// stored check state.
const char* launch_verdict_state_name(launch_verdict_state state);

// The badge line the shelf draws: "SUPPORTED — booted clean here before",
// "PROBABLY SUPPORTED — no known blocker found yet",
// "NOT SUPPORTED — <reason>", "Not checked yet".
std::string launch_verdict_line(const launch_verdict& v,
                                bool ran_clean_before = false);

// Whether `caps` describe a host that can judge a title at all. A scan run
// before the dashboard's D3D11 device/compositor exist would stamp every
// game NOT SUPPORTED for a host-timing reason, so scans wait for both.
bool launch_verdict_scan_caps_ready(const trt_host_caps& caps);

// The host capability probes the launch path fills by hand, in one place so
// the library scan judges by exactly what launch judges by.
trt_host_caps launch_verdict_host_caps();

// Pre-first-launch scan: synthesize the profile for `game_dir` (metadata and
// import tables of the selected title only — the same read the library scan
// and launch already do; no provisioning, no bridge registration) and run
// the preflight over it, which stores the verdict in profile.json. Returns
// false, leaving *out unknown, when the caps cannot judge yet or the title
// cannot be synthesized; the verdict then honestly stays unknown until a
// later scan or the first launch.
bool launch_verdict_scan(const std::string& game_dir,
                         const std::string& exe_hint,
                         const trt_host_caps& caps, launch_verdict* out);

// Same scan over a profile the caller just synthesized, so the library scan
// does not synthesize twice on a cache miss.
bool launch_verdict_scan_profile(const trt_engine_profile& prof,
                                 const trt_host_caps& caps,
                                 launch_verdict* out);

}  // namespace longan

#endif
