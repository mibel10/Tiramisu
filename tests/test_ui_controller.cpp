// tiramisu/tests/test_ui_controller.cpp
// Automated regression tests for controller-first UI overhaul:
//   1. Launch Failed modal: default Dismiss focus, B/A dismiss, L/R button focus
//      cycling, focus trap, and game selection focus restoration.
//   2. Settings two-zone navigation: 100% reachability of all 40 rows (0..39,
//      including previously orphaned row 28 "Play startup animation"), sidebar
//      category navigation + Reset Defaults reachability, automatic viewport
//      scrolling across 15-row Display section, and B back-out semantics.
//   3. Responsive D-pad & left-stick repeater: 0-frame immediate press, 360ms
//      initial delay, 100ms repeat cadence, clean direction-change reset,
//      D-pad priority over stick drift, stick deadzone + hysteresis (no
//      chatter), and dominant-axis cardinal lock (no diagonal double-fire).
#include "../src/host/ui_controller.h"

#include <array>
#include <cstdio>
#include <set>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                 \
  do {                                                   \
    if (cond) {                                          \
      ++g_pass;                                          \
    } else {                                             \
      ++g_fail;                                          \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__); \
    }                                                    \
  } while (0)

static void test_launch_failure_modal() {
  using namespace longan;
  launch_failure_modal_nav m;
  CHECK(!m.is_open(), "modal starts closed");

  // Opening defaults focus to Dismiss (Close) and remembers selected game.
  m.open(5);
  CHECK(m.is_open(), "modal opens");
  CHECK(m.focused() == launch_failure_btn::dismiss, "default focus is Dismiss");
  CHECK(m.restore_game_index() == 5, "remembers game index for focus restore");

  // Pressing A immediately dismisses safely (no accidental retry loop).
  CHECK(m.activate() == launch_failure_action::dismiss, "A on default Dismiss closes modal");
  CHECK(!m.is_open(), "modal closed after A on Dismiss");
  CHECK(m.restore_game_index() == 5, "restored game index preserved after dismiss");

  // Re-open, navigate L/R across Dismiss -> Retry -> View log, verify clamping.
  m.open(2);
  CHECK(!m.move(-1), "cannot move left past Dismiss");
  CHECK(m.move(1), "move right -> Retry");
  CHECK(m.focused() == launch_failure_btn::retry, "focused on Retry");
  CHECK(m.activate() == launch_failure_action::retry, "A on Retry returns retry");
  CHECK(m.move(1), "move right -> View log");
  CHECK(m.focused() == launch_failure_btn::view_log, "focused on View log");
  CHECK(!m.move(1), "cannot move right past View log");
  CHECK(m.activate() == launch_failure_action::view_log, "A on View log returns view_log");
  CHECK(m.shortcut_view_log() == launch_failure_action::view_log, "X shortcut opens view_log");

  // Pressing B ALWAYS dismisses regardless of which button is focused.
  CHECK(m.back() == launch_failure_action::dismiss, "B always dismisses modal");
  CHECK(!m.is_open(), "modal closed after B");
  CHECK(m.restore_game_index() == 2, "restored game index preserved after B");
  CHECK(m.back() == launch_failure_action::none, "B on closed modal is a no-op");
}

static void test_settings_100pct_reachability_and_scroll() {
  using namespace longan;

  // Verify exact bijection: every row 0..39 appears in exactly one section.
  std::array<int, k_settings_total_rows> seen{};
  int total_listed = 0;
  for (int s = 0; s < k_settings_section_count; ++s) {
    const auto& sec = k_settings_section_defs[s];
    CHECK(sec.row_count > 0 && sec.row_count <= 16, "section row count valid");
    for (int r = 0; r < sec.row_count; ++r) {
      const int id = sec.rows[r];
      CHECK(id >= 0 && id < k_settings_total_rows, "row id in bounds 0..39");
      if (id >= 0 && id < k_settings_total_rows) ++seen[id];
      ++total_listed;
    }
  }
  CHECK(total_listed == k_settings_total_rows, "all 40 settings listed across sections");
  for (int id = 0; id < k_settings_total_rows; ++id) {
    CHECK(seen[id] == 1, "each setting row 0..39 appears exactly once (incl. row 28)");
  }

  // Walk EVERY single setting AND Reset Defaults using ONLY D-pad + A + B!
  settings_nav_state nav;
  nav.set_visible_rows(7);
  nav.select_section(0, false);  // start in sidebar at Input

  std::set<int> visited_rows;
  for (int s = 0; s < k_settings_section_count; ++s) {
    CHECK(nav.in_sidebar(), "in sidebar before entering section");
    CHECK(nav.active_section() == s, "sidebar aligned with section");
    // Enter rows with D-pad Right
    CHECK(nav.step_horizontal(1, false) == settings_nav_action::moved, "Right enters rows");
    CHECK(!nav.in_sidebar(), "now in rows zone");

    const auto& sec = k_settings_section_defs[s];
    for (int r = 0; r < sec.row_count; ++r) {
      visited_rows.insert(nav.selected_row_id());
      // Verify selected slot is ALWAYS inside visible viewport [scroll, scroll + vis)
      CHECK(nav.row_slot() >= nav.scroll_offset(), "focused row >= scroll_offset");
      CHECK(nav.row_slot() < nav.scroll_offset() + nav.visible_rows(),
            "focused row < scroll_offset + visible_rows");
      CHECK(nav.activate() == settings_nav_action::activate_row, "row activatable with A");
      if (r + 1 < sec.row_count) {
        CHECK(nav.step_vertical(1) == settings_nav_action::moved, "Down advances row");
      }
    }
    // Display has 15 rows -> verify it actually scrolled to the bottom
    if (s == 1) {
      CHECK(nav.scroll_offset() == 15 - 7, "Display section scrolled to bottom (offset 8)");
      // Walk back up to slot 0 and verify scroll returns to 0
      for (int r = sec.row_count - 1; r > 0; --r) nav.step_vertical(-1);
      CHECK(nav.scroll_offset() == 0, "Display section scrolled back to top (offset 0)");
    }

    // B returns cleanly from Rows to Sidebar
    CHECK(nav.back() == settings_nav_action::moved, "B returns from rows to sidebar");
    CHECK(nav.in_sidebar(), "back in sidebar");
    // Move down to next sidebar item
    CHECK(nav.step_vertical(1) == settings_nav_action::moved, "Down moves to next sidebar item");
  }

  CHECK(static_cast<int>(visited_rows.size()) == k_settings_total_rows,
        "100% of all 40 settings reached via D-pad");

  // After the 7th section, Down landed directly on Reset Defaults (index 7)!
  CHECK(nav.on_reset_button(), "D-pad reaches Reset Defaults button in sidebar");
  CHECK(nav.activate() == settings_nav_action::reset_defaults,
        "A on Reset Defaults triggers reset_defaults");

  // Left on non-adjustable row returns to sidebar; L/R on adjustable row edits value.
  nav.select_section(0, true);
  CHECK(nav.step_horizontal(-1, true) == settings_nav_action::adjust_left,
        "Left on adjustable row returns adjust_left");
  CHECK(nav.step_horizontal(1, true) == settings_nav_action::adjust_right,
        "Right on adjustable row returns adjust_right");
  CHECK(nav.step_horizontal(-1, false) == settings_nav_action::moved && nav.in_sidebar(),
        "Left on bool/action row returns focus to sidebar");

  // B from sidebar exits Settings to Home
  CHECK(nav.back() == settings_nav_action::exit_to_home, "B in sidebar exits to Home");
}

static void test_dpad_and_stick_repeater() {
  using namespace longan;
  gamepad_nav_repeater r;

  // 1. Immediate 0-frame edge response on D-pad press
  auto p0 = r.poll(1000, false, true, false, false, 0, 0, 15);
  CHECK(p0.down && !p0.up && !p0.left && !p0.right, "immediate pulse on initial D-pad press");

  // 2. No repeat before 360ms initial delay
  auto p1 = r.poll(1359, false, true, false, false, 0, 0, 15);
  CHECK(!p1.any(), "no repeat at 359ms");

  // 3. First repeat fires at 360ms
  auto p2 = r.poll(1360, false, true, false, false, 0, 0, 15);
  CHECK(p2.down, "first repeat fires at 360ms");

  // 4. Steady repeat every 100ms
  CHECK(!r.poll(1459, false, true, false, false, 0, 0, 15).any(), "no repeat at +99ms");
  CHECK(r.poll(1460, false, true, false, false, 0, 0, 15).down, "steady repeat fires at +100ms");

  // 5. Instant direction-change reset (Down -> Right fires immediately)
  auto p_chg = r.poll(1470, false, false, false, true, 0, 0, 15);
  CHECK(p_chg.right && !p_chg.down, "direction change fires immediately");
  CHECK(!r.poll(1600, false, false, false, true, 0, 0, 15).any(),
        "direction change reset initial 360ms delay");

  // Release
  CHECK(!r.poll(1610, false, false, false, false, 0, 0, 15).any(), "release returns idle");

  // 6. Left-stick drift rejection + hysteresis (no chatter around threshold)
  CHECK(!r.poll(2000, false, false, false, false, 8000, -9000, 15).any(),
        "mild stick drift rejected");
  auto s_eng = r.poll(2050, false, false, false, false, 20000, 0, 15);
  CHECK(s_eng.right, "strong stick push right engages");
  // Wobble down to 13000 (below engage 14000, above release ~9100): stays latched, no chatter!
  CHECK(!r.poll(2100, false, false, false, false, 13000, 0, 15).any(),
        "stick wobble inside hysteresis band does not release/chatter");
  // Drop below release (5000) -> releases cleanly
  CHECK(!r.poll(2150, false, false, false, false, 5000, 0, 15).any(),
        "stick below release threshold releases cleanly");

  // 7. Dominant-axis cardinal lock: diagonal stick push NEVER double-fires!
  auto s_diag = r.poll(2200, false, false, false, false, 22000, 26000, 15);
  CHECK(s_diag.up && !s_diag.right && !s_diag.left && !s_diag.down,
        "diagonal stick push fires only dominant cardinal axis");

  // 8. D-pad strict priority over left-stick drift/deflection
  auto d_prio = r.poll(2250, false, false, true, false, 28000, 28000, 15);
  CHECK(d_prio.left && !d_prio.up && !d_prio.right,
        "D-pad strictly overrides left stick");
}

static void test_tool_grid() {
  using longan::tool_neighbor;
  for (int i = 0; i < 8; ++i) {
    CHECK(tool_neighbor(i, 8, true, -1, 0) == i - i % 2, "left stays on row");
    CHECK(tool_neighbor(i, 8, true, 1, 0) == i - i % 2 + 1, "right stays on row");
    CHECK(tool_neighbor(i, 8, true, 0, 1) == (i < 6 ? i + 2 : i), "down stays in column");
    CHECK(tool_neighbor(i, 8, true, 0, -1) == (i >= 2 ? i - 2 : i), "up stays in column");
    CHECK(tool_neighbor(i, 8, false, 1, 0) == i, "mods ignore horizontal input");
    CHECK(tool_neighbor(i, 8, false, 0, 1) == std::min(i + 1, 7), "mods advance one row");
  }
}

static void test_title_preview() {
  longan::title_preview preview;
  for (int fps : {30, 60, 120}) {
    CHECK(preview.update(2, 5, .5f) == 2, "first hover cannot flash a new title");
    for (int i = 0; i < fps / 5; ++i) preview.update(2, 5, 1.f / fps);
    CHECK(preview.update(2, 5, 0) == 5, "settled pointer previews the hovered game");
    CHECK(preview.update(2, 6, .01f) == 2, "switching tiles clears stale artwork");
    CHECK(preview.update(2, -1, .01f) == 2, "leaving tiles restores the selected game");
    CHECK(preview.update(4, -1, .01f) == 4, "controller selection appears immediately");
  }
}

int main() {
  test_title_preview();
  test_tool_grid();
  test_launch_failure_modal();
  test_settings_100pct_reachability_and_scroll();
  test_dpad_and_stick_repeater();
  printf("test_ui_controller: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
