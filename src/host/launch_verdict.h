// tiramisu/src/host/launch_verdict.h
// The pre-launch half of the verdict: will this game boot?
//
// The runtime already answers that at launch time
// (trt_engine_launch_preflight) and writes the answer into
// <game_dir>/.tiramisu/profile.json ("preflight"). This module reads that
// stored answer back for the shelf, so a game can say "may not boot" before
// the user presses Play — and it says it in plain words, not blocker codes.
//
// Warn-only: the badge never blocks a launch. No UI here: ui.cpp draws the
// badge, dashboard_shelf.cpp reads the record once per selection.
#ifndef TIRAMISU_HOST_LAUNCH_VERDICT_H
#define TIRAMISU_HOST_LAUNCH_VERDICT_H

#include <string>

namespace longan {

// What the shelf can say about the selected game. `unknown` is the honest
// answer when no verdict has ever been stored (the game was never launched
// and its profile never checked).
enum class launch_verdict_state { unknown = 0, should_boot = 1, may_not_boot = 2 };

struct launch_verdict {
  launch_verdict_state state = launch_verdict_state::unknown;
  unsigned blockers = 0;  // OR of trt_preflight_blocker, from profile.json
  std::string reason;     // plain words for the first blocker; empty if none
};

// Plain words for one trt_preflight_blocker flag ("uses anti-cheat the console
// can't run"). nullptr when this build has no words for the flag.
const char* launch_verdict_flag_words(unsigned flag);

// The first blocker in bit order, in plain words. Empty when `blockers` is 0.
std::string launch_verdict_reason(unsigned blockers);

// Read <game_dir>/.tiramisu/profile.json and fill the stored verdict.
// Returns false, leaving *out unknown, when the file is missing or carries no
// "preflight" verdict (a game that was never checked).
bool launch_verdict_read(const std::string& game_dir, launch_verdict* out);

// The badge line the shelf draws: "Should boot", "May not boot — <reason>",
// "Unknown — not checked yet".
std::string launch_verdict_line(const launch_verdict& v);

// Whether the x86_steam blocker is a hard launch refusal. It is, for a
// native x86 image: the 32-bit engine has no completed 32-bit title and
// the Steam shim is the 64-bit ABI. A managed PE32 image is exempt: it
// runs under Mono, not the x86 engine (the blocker is Steam+PE32 only).
bool launch_verdict_blocks_x86_steam(unsigned blockers, bool is_managed);

}  // namespace longan

#endif
