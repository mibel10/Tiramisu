// tiramisu/tests/test_launch_stage.cpp
// Offline checks for the launch loader's stage machine: stages advance in the
// order the launch really runs them and never backwards, a failure freezes the
// bar at the failed stage with a plain-words stopped line, a first frame
// completes the launch, and the audio-trigger wiring fires exactly one cue per
// real transition (no cue for a redraw that did not move anything).
#include "../src/host/launch_stage.h"

#include <cstdio>
#include <string>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                            \
  do {                                                               \
    ++checks;                                                        \
    if (cond) {                                                      \
      printf("PASS %s\n", what);                                     \
    } else {                                                         \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);          \
      ++failures;                                                    \
    }                                                                \
  } while (0)

static bool contains(const std::string& hay, const char* needle) {
  return hay.find(needle) != std::string::npos;
}

int main() {
  using longan::launch_cue;
  using longan::launch_cue_for;
  using longan::launch_stage;
  using longan::launch_stage_get;
  using longan::launch_stage_progress;
  using longan::launch_stage_state;

  // --- the words the loader shows ----------------------------------------
  CHECK(std::string(longan::launch_stage_line(launch_stage::pulling)) ==
            "Pulling game files\u2026",
        "pulling stage line says pulling game files");
  CHECK(contains(longan::launch_stage_line(launch_stage::building), "Building"),
        "building stage line says building the engine");
  CHECK(contains(longan::launch_stage_line(launch_stage::wrapping),
                 "Wrapping Windows calls"),
        "wrapping stage line says wrapping Windows calls");
  CHECK(contains(longan::launch_stage_line(launch_stage::starting), "Starting"),
        "starting stage line says starting the game");
  CHECK(contains(longan::launch_stage_line(launch_stage::first_frame), "first frame"),
        "first frame stage line waits for the first frame");
  CHECK(std::string(longan::launch_stage_stopped_line(launch_stage::wrapping)) ==
            "Stopped while wrapping Windows calls for Xbox",
        "a stopped stage reads as plain words");

  // --- idle / begin -------------------------------------------------------
  longan::launch_stage_reset();
  auto s = launch_stage_get();
  CHECK(s.state == launch_stage_state::idle && s.stage == launch_stage::pulling,
        "idle before a launch");
  CHECK(!longan::launch_stage_active() && !longan::launch_stage_loader_active(),
        "an idle stage machine owns nothing");
  CHECK(launch_stage_progress(s) == 0.0f, "idle bar is empty");

  longan::launch_stage_begin();
  s = launch_stage_get();
  CHECK(s.state == launch_stage_state::running && s.stage == launch_stage::pulling,
        "a launch begins at the pulling stage");
  CHECK(longan::launch_stage_active() && longan::launch_stage_loader_active(),
        "a running launch owns the screen before guest code");

  // --- stages advance in order, never backwards --------------------------
  longan::launch_stage_set(launch_stage::building);
  CHECK(launch_stage_get().stage == launch_stage::building,
        "stage advances pulling -> building");
  longan::launch_stage_set(launch_stage::wrapping);
  CHECK(launch_stage_get().stage == launch_stage::wrapping,
        "stage advances building -> wrapping");
  longan::launch_stage_set(launch_stage::pulling);
  CHECK(launch_stage_get().stage == launch_stage::wrapping,
        "a late report never moves the bar backwards");
  longan::launch_stage_set(launch_stage::starting);
  CHECK(launch_stage_get().stage == launch_stage::starting,
        "stage advances wrapping -> starting");
  CHECK(!longan::launch_stage_loader_active(),
        "once guest code starts the guest owns the swapchain");
  CHECK(launch_stage_progress(launch_stage_get()) == 3.0f / 5.0f,
        "the bar fills one step per completed stage boundary, not on a timer");

  // --- failure freezes the stage -----------------------------------------
  longan::launch_stage_set(launch_stage::first_frame);
  longan::launch_stage_fail(0x80004005u);
  s = launch_stage_get();
  CHECK(s.state == launch_stage_state::failed, "a failure is a failed launch");
  CHECK(s.stage == launch_stage::first_frame, "the failure freezes the current stage");
  CHECK(s.code == 0x80004005u, "the failure keeps its code");
  CHECK(launch_stage_progress(s) == 4.0f / 5.0f,
        "a failure leaves the bar at the last confirmed stage boundary");
  longan::launch_stage_set(launch_stage::starting);
  CHECK(launch_stage_get().stage == launch_stage::first_frame &&
            launch_stage_get().state == launch_stage_state::failed,
        "nothing moves after the failure");
  longan::launch_stage_complete();
  CHECK(launch_stage_get().state == launch_stage_state::failed,
        "a late first frame cannot overwrite the failure");
  CHECK(contains(longan::launch_stage_stopped_line(launch_stage_get().stage),
                 "first frame"),
        "the stopped line names where it died");

  // --- success completes and dismisses -----------------------------------
  longan::launch_stage_begin();
  longan::launch_stage_set(launch_stage::building);
  longan::launch_stage_complete();
  s = launch_stage_get();
  CHECK(s.state == launch_stage_state::completed, "the first frame completes the launch");
  CHECK(launch_stage_progress(s) == 1.0f, "a completed launch shows a full bar");
  CHECK(!longan::launch_stage_active(), "a completed loader dismisses");
  longan::launch_stage_fail(1);
  CHECK(launch_stage_get().state == launch_stage_state::completed,
        "a failure after completion is ignored");

  // --- a retry begins a fresh launch -------------------------------------
  longan::launch_stage_begin();
  s = launch_stage_get();
  CHECK(s.state == launch_stage_state::running && s.stage == launch_stage::pulling &&
            s.code == 0,
        "begin restarts from the first stage with no stale code");
  longan::launch_stage_reset();
  CHECK(launch_stage_get().state == launch_stage_state::idle, "reset returns to idle");

  // --- audio cue wiring: one cue per real transition ----------------------
  longan::launch_stage_snapshot idle{};
  longan::launch_stage_snapshot running{};
  running.state = launch_stage_state::running;
  running.stage = launch_stage::pulling;
  longan::launch_stage_snapshot later = running;
  later.stage = launch_stage::wrapping;
  longan::launch_stage_snapshot failed = later;
  failed.state = launch_stage_state::failed;
  failed.code = 0xC0000005u;
  longan::launch_stage_snapshot completed = later;
  completed.state = launch_stage_state::completed;

  CHECK(launch_cue_for(idle, running) == launch_cue::launch_start,
        "opening the loader fires the launch sound");
  CHECK(launch_cue_for(idle, failed) == launch_cue::error,
        "a launch that died before its first drawn frame still sounds the error");
  CHECK(launch_cue_for(running, later) == launch_cue::stage_advance,
        "a stage advance fires the stage sound");
  CHECK(launch_cue_for(later, failed) == launch_cue::error,
        "a stop fires the error tone");
  CHECK(launch_cue_for(running, running) == launch_cue::none,
        "a redraw with no transition is silent");
  CHECK(launch_cue_for(failed, failed) == launch_cue::none,
        "a held failure is silent after the first frame");
  CHECK(launch_cue_for(completed, completed) == launch_cue::none,
        "a completed loader is silent");
  CHECK(launch_cue_for(failed, running) == launch_cue::launch_start,
        "retrying from a failure sounds like a launch again");
  CHECK(launch_cue_for(completed, running) == launch_cue::launch_start,
        "launching a second game sounds like a launch");
  // A stage advance and a failure in the same frame is a failure: the bar
  // freezes, so the error tone is the right cue.
  CHECK(launch_cue_for(running, failed) == launch_cue::error,
        "a failure outranks a same-frame stage move");

  printf("\n%d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
