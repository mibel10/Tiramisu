// tiramisu/tests/test_overlay.cpp
// Offline checks for the in-game overlay state machine (overlay_state.h):
// open gating on a running guest, toggle, wrap navigation, page flow,
// launch/home actions, back behavior, the TFX page (row cycling, Left/Right
// adjust, back), and the guest-exit auto-close.
#include <cstdio>

#include "../src/host/overlay_state.h"

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg)                          \
  do {                                            \
    if (cond) {                                   \
      ++g_pass;                                   \
      printf("PASS %s\n", msg);                   \
    } else {                                      \
      ++g_fail;                                   \
      printf("FAIL %s\n", msg);                   \
    }                                             \
  } while (0)

using longan::overlay_action;
using longan::overlay_page;
using longan::overlay_state;
using longan::overlay_tfx_values;

int main() {
  // Closed by default; cannot open without a guest.
  {
    overlay_state s;
    CHECK(!s.open, "overlay starts closed");
    CHECK(!s.open_menu(), "open without a guest is a no-op");
    CHECK(!s.open, "still closed after guest-less open attempt");
    CHECK(!s.toggle(), "toggle without a guest stays closed");
    s.nav(1);
    CHECK(s.root_sel == 0, "nav while closed is a no-op");
    CHECK(s.activate() == overlay_action::none,
          "activate while closed is none");
    CHECK(s.adjust(1) == overlay_action::none,
          "adjust while closed is none");
    CHECK(!s.back(), "back while closed does not request close");
  }

  // Open over a guest; root navigation wraps across the 5 rows.
  {
    overlay_state s;
    s.set_guest_running(true);
    s.set_game_count(12);
    CHECK(s.open_menu(), "open over a running guest works");
    CHECK(s.open && s.page == overlay_page::root && s.root_sel == 0,
          "opens on root with Resume selected");
    CHECK(!s.open_menu(), "double open is a no-op");
    s.nav(-1);
    CHECK(s.root_sel == 4, "nav up wraps to Tiramisu Home");
    s.nav(1);
    CHECK(s.root_sel == 0, "nav down wraps back to Resume");
    s.nav(2);
    CHECK(s.root_sel == 2, "nav +2 lands on Steam");
    s.nav(1);
    CHECK(s.root_sel == 3, "TFX sits between Steam and Home");
    s.nav(-1);
    CHECK(s.root_sel == 2, "back up to Steam");
    s.nav(-1);
    CHECK(s.root_sel == 1, "nav -1 from Steam lands on Switch Game");
    s.nav(-1);
    CHECK(s.root_sel == 0, "nav -1 from Switch Game lands on Resume");
    s.nav(2);
    CHECK(s.activate() == overlay_action::page_changed &&
              s.page == overlay_page::steam,
          "Steam row enters the Steam page");
    s.nav(1);
    CHECK(s.page == overlay_page::steam, "nav on Steam page is a no-op");
    CHECK(s.activate() == overlay_action::none,
          "activate on Steam page is none (read-only)");
    CHECK(!s.back() && s.page == overlay_page::root,
          "back from Steam returns to root without closing");
  }

  // Switch Game page: selection, clamping, launch action.
  {
    overlay_state s;
    s.set_guest_running(true);
    s.set_game_count(3);
    s.open_menu();
    s.nav(1);
    CHECK(s.activate() == overlay_action::page_changed &&
              s.page == overlay_page::switch_game,
          "Switch Game row enters the shelf page");
    s.nav(-1);
    CHECK(s.game_sel == 2, "shelf nav wraps to the last game");
    s.nav(1);
    CHECK(s.game_sel == 0, "shelf nav wraps back to the first game");
    CHECK(s.activate() == overlay_action::launch_game,
          "activating a game yields launch_game");
    s.set_game_count(0);
    CHECK(s.game_sel == 0, "empty shelf clamps the selection");
    CHECK(s.activate() == overlay_action::none,
          "activating an empty shelf is none");
    CHECK(!s.back() && s.page == overlay_page::root,
          "back from shelf returns to root");
    CHECK(s.back(), "back at root requests close");
  }

  // Resume / Home actions and the toggle.
  {
    overlay_state s;
    s.set_guest_running(true);
    CHECK(s.toggle() && s.open, "toggle opens over a guest");
    CHECK(s.activate() == overlay_action::resume,
          "Resume row yields resume");
    s.nav(4);
    CHECK(s.activate() == overlay_action::go_home,
          "Home row yields go_home");
    CHECK(!s.toggle() && !s.open, "toggle closes");
  }

  // TFX page: entry from the root, wrap navigation, every row cycling its
  // value and reporting tfx_changed, D-pad Left/Right adjust, and back().
  // The settings write itself is main.cpp's side effect (not linkable
  // offline); this drives the state machine that decides which value the
  // host writes and which toast it shows.
  {
    overlay_state s;
    s.set_guest_running(true);
    s.set_game_count(3);
    s.open_menu();
    s.nav(3);
    CHECK(s.root_sel == 3, "root nav reaches the TFX row");
    CHECK(s.activate() == overlay_action::page_changed &&
              s.page == overlay_page::tfx,
          "TFX row enters the TFX page");
    CHECK(s.item_count() == overlay_state::k_tfx_rows &&
              s.item_count() == 5,
          "TFX page has 5 rows");
    CHECK(s.selected() == 0, "TFX page opens on the first row");
    s.nav(-1);
    CHECK(s.tfx_sel == 4, "TFX nav up wraps to Sharpness");
    s.nav(1);
    CHECK(s.tfx_sel == 0, "TFX nav down wraps back to Upscale");

    overlay_tfx_values def{};  // the settings.h defaults: off/auto/off/720p/80
    s.set_tfx(def);

    // A on each row cycles that row's value and reports tfx_changed.
    s.tfx_sel = longan::k_tfx_row_upscale;
    CHECK(s.activate() == overlay_action::tfx_changed && s.tfx.upscale,
          "activating Upscale turns it on");
    CHECK(s.activate() == overlay_action::tfx_changed && !s.tfx.upscale,
          "activating Upscale again turns it off");
    s.tfx_sel = longan::k_tfx_row_frame_gen;
    CHECK(s.activate() == overlay_action::tfx_changed && s.tfx.frame_gen == 1,
          "Frame Gen off -> auto");
    s.activate();
    CHECK(s.tfx.frame_gen == 2, "Frame Gen auto -> on");
    s.activate();
    CHECK(s.tfx.frame_gen == 0, "Frame Gen on -> off (wraps)");
    s.tfx_sel = longan::k_tfx_row_mode;
    CHECK(s.activate() == overlay_action::tfx_changed && s.tfx.mode == 1,
          "Mode auto -> fsr1");
    s.activate();
    CHECK(s.tfx.mode == 2, "Mode fsr1 -> integer");
    s.activate();
    CHECK(s.tfx.mode == 3, "Mode integer -> rcas");
    s.activate();
    CHECK(s.tfx.mode == 0, "Mode rcas -> auto (wraps)");
    s.tfx_sel = longan::k_tfx_row_internal_res;
    CHECK(s.activate() == overlay_action::tfx_changed &&
              s.tfx.internal_w == 960 && s.tfx.internal_h == 540,
          "Internal Res 720p -> 540p");
    s.activate();
    CHECK(s.tfx.internal_w == 1920 && s.tfx.internal_h == 1080,
          "Internal Res 540p -> 1080p");
    s.activate();
    CHECK(s.tfx.internal_w == 1280 && s.tfx.internal_h == 720,
          "Internal Res 1080p -> 720p (wraps)");
    s.tfx_sel = longan::k_tfx_row_sharpness;
    CHECK(s.activate() == overlay_action::tfx_changed && s.tfx.sharpness == 90,
          "Sharpness 80 -> 90");
    s.activate();
    CHECK(s.tfx.sharpness == 100, "Sharpness 90 -> 100");
    s.activate();
    CHECK(s.tfx.sharpness == 0, "Sharpness 100 -> 0 (wraps)");

    // D-pad Left/Right: sharpness steps of 10, internal res both ways.
    s.set_tfx(def);
    s.tfx_sel = longan::k_tfx_row_sharpness;
    CHECK(s.adjust(-1) == overlay_action::tfx_changed &&
              s.tfx.sharpness == 70,
          "Left steps sharpness down by 10");
    s.adjust(-1);
    CHECK(s.tfx.sharpness == 60, "Left steps sharpness down again");
    s.adjust(1);
    CHECK(s.tfx.sharpness == 70, "Right steps sharpness back up");
    s.tfx.sharpness = 0;
    s.adjust(-1);
    CHECK(s.tfx.sharpness == 100, "Left from 0 wraps to 100");
    s.tfx.sharpness = 100;
    s.adjust(1);
    CHECK(s.tfx.sharpness == 0, "Right from 100 wraps to 0");
    s.tfx_sel = longan::k_tfx_row_internal_res;
    CHECK(s.adjust(-1) == overlay_action::tfx_changed &&
              s.tfx.internal_w == 1920 && s.tfx.internal_h == 1080,
          "Left walks Internal Res backwards to 1080p");
    s.adjust(1);
    CHECK(s.tfx.internal_w == 1280 && s.tfx.internal_h == 720,
          "Right walks Internal Res back to 720p");
    // A size from outside the walk (the dashboard's 1600x900) enters it
    // at 720p on the first step.
    overlay_tfx_values odd{};
    odd.internal_w = 1600;
    odd.internal_h = 900;
    s.set_tfx(odd);
    s.activate();
    CHECK(s.tfx.internal_w == 1280 && s.tfx.internal_h == 720,
          "an off-list size enters the walk at 720p");
    // Left/Right on the three toggle/cycle rows is a no-op: A is the way.
    s.set_tfx(def);
    s.tfx_sel = longan::k_tfx_row_upscale;
    CHECK(s.adjust(1) == overlay_action::none && !s.tfx.upscale,
          "adjust on the Upscale row changes nothing");
    s.tfx_sel = longan::k_tfx_row_mode;
    CHECK(s.adjust(-1) == overlay_action::none && s.tfx.mode == 0,
          "adjust on the Mode row changes nothing");
    // Back from the TFX page returns to root without closing; back at the
    // root asks the host to close.
    CHECK(!s.back() && s.page == overlay_page::root && s.open,
          "back from the TFX page returns to root without closing");
    CHECK(s.back(), "back at root requests close");
  }

  // Guest exit closes the overlay from any page.
  {
    overlay_state s;
    s.set_guest_running(true);
    s.set_game_count(5);
    s.open_menu();
    s.nav(1);
    s.activate();
    CHECK(s.page == overlay_page::switch_game, "on shelf page before exit");
    s.set_guest_running(false);
    CHECK(!s.open && s.page == overlay_page::root,
          "guest exit closes the overlay");
    CHECK(!s.open_menu(), "cannot reopen after the guest is gone");

    // ... including from the TFX page, mid-configuration.
    overlay_state t;
    t.set_guest_running(true);
    t.open_menu();
    t.nav(3);
    t.activate();
    CHECK(t.page == overlay_page::tfx, "on TFX page before exit");
    t.set_guest_running(false);
    CHECK(!t.open && t.page == overlay_page::root,
          "guest exit closes the overlay from the TFX page");
    CHECK(!t.open_menu(), "cannot reopen the TFX page without a guest");
  }

  // Robustness: rapid open / close / nav / activate / back / adjust.
  // The overlay state is mutated on the host loop while the Present hook
  // draws it, so the machine must stay consistent under exactly the
  // interleaving a player mashing buttons produces: no selection ever
  // leaves its page's range, the page is always a real page, and a close
  // always lands back on the root. (The cross-thread serialization itself
  // lives in ui.cpp's g_overlay_draw_mu / g_toast_mu and is not linkable
  // offline; this proves the state it guards cannot corrupt.)
  {
    overlay_state s;
    s.set_guest_running(true);
    s.set_game_count(11);
    auto invariants = [&]() {
      const int n = s.item_count();
      const int sel = s.selected();
      return n >= 0 && sel >= 0 && (n == 0 || sel < n) &&
             (s.page == overlay_page::root ||
              s.page == overlay_page::switch_game ||
              s.page == overlay_page::steam ||
              s.page == overlay_page::tfx);
    };
    bool ok = true;
    for (int round = 0; round < 200; ++round) {
      if (!s.open) s.open_menu();
      // Mash: nav both ways, activate, adjust, back, sometimes close.
      s.nav((round % 3) - 1);
      if (round % 5 == 0) s.activate();
      if (round % 7 == 0) s.adjust((round % 2) ? 1 : -1);
      if (round % 11 == 0) s.back();
      if (round % 13 == 0) s.close();
      if (!invariants()) { ok = false; break; }
      // Reopen after a close so the next round keeps mashing.
      if (!s.open) s.open_menu();
      if (!invariants()) { ok = false; break; }
    }
    CHECK(ok, "200 rounds of open/nav/activate/adjust/back/close keep the state consistent");
    CHECK(s.open, "still open after the mash (reopened on close)");
    // The TFX page specifically: cycle every row hard and confirm the
    // snapshot values stay on their walks.
    s.close();
    s.open_menu();
    s.nav(3);
    s.activate();
    CHECK(s.page == overlay_page::tfx, "mash ends on the TFX page");
    overlay_tfx_values def{};
    s.set_tfx(def);
    for (int i = 0; i < 50; ++i) {
      s.tfx_sel = i % overlay_state::k_tfx_rows;
      s.activate();
      s.adjust(1);
      s.adjust(-1);
      if (!invariants()) { ok = false; break; }
    }
    CHECK(ok, "50 rounds of TFX row cycling keep the state consistent");
    CHECK(s.tfx.internal_w > 0 && s.tfx.internal_h > 0,
          "internal res stays a real size after heavy cycling");
    CHECK(s.tfx.sharpness >= 0 && s.tfx.sharpness <= 100,
          "sharpness stays in 0..100 after heavy cycling");
    CHECK(s.tfx.mode >= 0 && s.tfx.mode <= 3,
          "mode stays in 0..3 after heavy cycling");
    CHECK(s.tfx.frame_gen >= 0 && s.tfx.frame_gen <= 2,
          "frame-gen stays in 0..2 after heavy cycling");
    // A close from the TFX page always lands on root, never a torn page.
    s.close();
    CHECK(!s.open && s.page == overlay_page::root,
          "close from the TFX page lands on root");
  }

  printf("RESULT: %s (%d passed, %d failed)\n", g_fail ? "FAIL" : "ALL PASS",
         g_pass, g_fail);
  return g_fail ? 1 : 0;
}
