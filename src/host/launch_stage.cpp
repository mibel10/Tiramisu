// tiramisu/src/host/launch_stage.cpp
// Stage reporting for the launch loader (see the header).
#include "launch_stage.h"

#include <atomic>
#include <cstddef>

namespace longan {
namespace {

std::atomic<int> g_stage{static_cast<int>(launch_stage::pulling)};
std::atomic<int> g_state{static_cast<int>(launch_stage_state::idle)};
std::atomic<uint32_t> g_code{0};

constexpr int k_stage_count = static_cast<int>(launch_stage::count);

bool stage_index_valid(int index) { return index >= 0 && index < k_stage_count; }

const char* const k_stage_lines[k_stage_count] = {
    "Pulling game files\u2026",
    "Building the engine\u2026",
    "Wrapping Windows calls for Xbox\u2026",
    "Starting the game\u2026",
    "Waiting for the first frame\u2026",
};

const char* const k_stage_names[k_stage_count] = {
    "Pulling game files",
    "Building the engine",
    "Wrapping Windows calls for Xbox",
    "Starting the game",
    "Waiting for the first frame",
};

// One static buffer: the loader builds this line once per failed frame, never
// concurrently from two threads (the UI thread is the only reader).
char g_stopped_line[96];

}  // namespace

void launch_stage_begin() {
  g_stage.store(static_cast<int>(launch_stage::pulling));
  g_code.store(0);
  g_state.store(static_cast<int>(launch_stage_state::running));
}

void launch_stage_set(launch_stage stage) {
  if (g_state.load() != static_cast<int>(launch_stage_state::running)) return;
  const int next = static_cast<int>(stage);
  if (!stage_index_valid(next)) return;
  int current = g_stage.load();
  while (next > current &&
         !g_stage.compare_exchange_weak(current, next)) {
  }
}

void launch_stage_fail(uint32_t code) {
  int expected = static_cast<int>(launch_stage_state::running);
  if (g_state.compare_exchange_strong(expected,
                                      static_cast<int>(launch_stage_state::failed))) {
    g_code.store(code);
  }
}

void launch_stage_complete() {
  int expected = static_cast<int>(launch_stage_state::running);
  g_state.compare_exchange_strong(expected,
                                  static_cast<int>(launch_stage_state::completed));
}

void launch_stage_reset() {
  g_state.store(static_cast<int>(launch_stage_state::idle));
  g_stage.store(static_cast<int>(launch_stage::pulling));
  g_code.store(0);
}

launch_stage_snapshot launch_stage_get() {
  launch_stage_snapshot snapshot;
  const int stage = g_stage.load();
  snapshot.stage = stage_index_valid(stage) ? static_cast<launch_stage>(stage)
                                            : launch_stage::pulling;
  snapshot.state = static_cast<launch_stage_state>(g_state.load());
  snapshot.code = g_code.load();
  return snapshot;
}

bool launch_stage_active() {
  const auto state = launch_stage_get().state;
  return state == launch_stage_state::running || state == launch_stage_state::failed;
}

bool launch_stage_loader_active() {
  const auto snapshot = launch_stage_get();
  return snapshot.state == launch_stage_state::running &&
         snapshot.stage != launch_stage::starting;
}

const char* launch_stage_line(launch_stage stage) {
  const int index = static_cast<int>(stage);
  return stage_index_valid(index) ? k_stage_lines[index] : k_stage_lines[0];
}

const char* launch_stage_name(launch_stage stage) {
  const int index = static_cast<int>(stage);
  return stage_index_valid(index) ? k_stage_names[index] : k_stage_names[0];
}

const char* launch_stage_stopped_line(launch_stage stage) {
  const int index = stage_index_valid(static_cast<int>(stage))
                        ? static_cast<int>(stage)
                        : 0;
  constexpr const char* k_prefix = "Stopped while ";
  size_t at = 0;
  while (k_prefix[at] != '\0' && at + 1 < sizeof(g_stopped_line)) {
    g_stopped_line[at] = k_prefix[at];
    ++at;
  }
  const char* rest = k_stage_names[index];
  // "Pulling" reads as an action; the stopped line wants the gerund, which is
  // exactly what the stage line already is. Lowercase the first letter.
  for (size_t i = 0; rest[i] != '\0' && at + 1 < sizeof(g_stopped_line); ++i) {
    char c = rest[i];
    if (i == 0 && c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    g_stopped_line[at++] = c;
  }
  g_stopped_line[at] = '\0';
  return g_stopped_line;
}

float launch_stage_progress(const launch_stage_snapshot& snapshot) {
  const int stage = static_cast<int>(snapshot.stage);
  const int index = stage_index_valid(stage) ? stage : 0;
  if (snapshot.state == launch_stage_state::completed) return 1.0f;
  return static_cast<float>(index) / static_cast<float>(k_stage_count);
}

launch_cue launch_cue_for(const launch_stage_snapshot& before,
                          const launch_stage_snapshot& after) {
  if (after.state == launch_stage_state::failed &&
      before.state != launch_stage_state::failed) {
    // Also covers a launch that failed before its first drawn frame: the user
    // still hears that it stopped.
    return launch_cue::error;
  }
  if (before.state != launch_stage_state::running &&
      after.state == launch_stage_state::running) {
    return launch_cue::launch_start;
  }
  if (before.state == launch_stage_state::running &&
      after.state == launch_stage_state::running &&
      static_cast<int>(after.stage) > static_cast<int>(before.stage)) {
    return launch_cue::stage_advance;
  }
  return launch_cue::none;
}

}  // namespace longan
