// tiramisu/src/host/launch_stage.h
// The live half of a launch: which real stage the launch is in, so the loader
// can say it in plain words and advance its bar on stage boundaries.
//
// A launch is a handful of observable steps (synthesize + depot, engine
// provision, Windows-call wrapping, guest start, first frame). This module is
// the tiny shared state the launch path writes and the UI reads each frame:
// atomics only, no threads, no blocking, and no strings on the hot path. The
// wording lives here too so the loader and the tests read the same words.
//
// It is deliberately free of Windows types: tests/test_launch_stage.cpp builds
// it standalone on the Linux gate.
#ifndef TIRAMISU_HOST_LAUNCH_STAGE_H
#define TIRAMISU_HOST_LAUNCH_STAGE_H

#include <cstdint>

namespace longan {

// The real launch steps, in the order they happen. Never reorder: the bar is
// stage-based and a stage may only move forward.
enum class launch_stage : int {
  pulling = 0,      // synthesize/classify the game + prepare its files
  building = 1,     // engine profile provisioned, runtime initialised
  wrapping = 2,     // imports resolved, image mapped, Windows calls wrapped
  starting = 3,     // guest entry / managed runtime about to run
  first_frame = 4,  // the guest presented its first frame
  count = 5,
};

enum class launch_stage_state : int {
  idle = 0,       // no launch is being shown
  running = 1,    // the launch is in flight
  failed = 2,     // the launch stopped; the stage is where it stopped
  completed = 3,  // first frame arrived
};

struct launch_stage_snapshot {
  launch_stage stage = launch_stage::pulling;
  launch_stage_state state = launch_stage_state::idle;
  uint32_t code = 0;  // failure code, 0 while running
};

// ---- launch side (main.cpp / run_game / the present hook) -----------------
// Begin a fresh launch at the first stage. Called once per clicked launch.
void launch_stage_begin();
// Enter a stage. Monotonic: a late or repeated report never moves backwards,
// and a stage report after the launch failed/completed is ignored.
void launch_stage_set(launch_stage stage);
// The launch stopped. The stage freezes where it was.
void launch_stage_fail(uint32_t code);
// The first frame arrived (or the guest ended cleanly).
void launch_stage_complete();
// Drop back to idle (dismiss/retry/new session).
void launch_stage_reset();

// ---- UI side --------------------------------------------------------------
launch_stage_snapshot launch_stage_get();
// True while the loader owns the screen: running or failed.
bool launch_stage_active();
// True only while the guest code has not started yet. The dashboard may keep
// drawing the loader during host-only setup (synthesize/depot/mapping); once
// the guest runs, the guest's own frames own the swapchain.
bool launch_stage_loader_active();

// Plain words for a stage ("Pulling game files…").
const char* launch_stage_line(launch_stage stage);
// The same words without the ellipsis, for logs and tests.
const char* launch_stage_name(launch_stage stage);
// The frozen-on-failure line ("Stopped while wrapping Windows calls").
// Returned buffer is static; one failure line is built at a time.
const char* launch_stage_stopped_line(launch_stage stage);

// Fraction of the launch the bar shows. Completed stages count fully; the
// current one does not, so a failure freezes the bar at the last confirmed
// boundary instead of guessing.
float launch_stage_progress(const launch_stage_snapshot& snapshot);

// ---- audio trigger wiring -------------------------------------------------
// The cue the loader should play between two observations. Pure, so the
// trigger wiring is testable with no audio device.
enum class launch_cue { none, launch_start, stage_advance, error };
launch_cue launch_cue_for(const launch_stage_snapshot& before,
                          const launch_stage_snapshot& after);

}  // namespace longan

#endif  // TIRAMISU_HOST_LAUNCH_STAGE_H
