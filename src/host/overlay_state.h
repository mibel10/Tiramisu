// tiramisu/src/host/overlay_state.h
// Pure state machine for the in-game overlay menu (F9 / View+Menu /
// POST /api/overlay). No rendering, no OS calls: ui.cpp owns the pixels,
// main.cpp owns the side effects (stop the guest, the launch funnel, the
// input starve, the TFX settings write). Header-only and dependency-free so
// tests/test_overlay.cpp can drive it without the Xbox or the D2D stack.
#ifndef TIRAMISU_OVERLAY_STATE_H
#define TIRAMISU_OVERLAY_STATE_H

namespace longan {

enum class overlay_page : int { root = 0, switch_game = 1, steam = 2, tfx = 3 };

enum class overlay_action : int {
  none = 0,
  resume = 1,       // close the overlay, back to the game
  go_home = 2,      // stop the guest, return to the launcher
  launch_game = 3,  // stop the guest, launch the selected game (funnel)
  page_changed = 4, // internal transition only; no host side effect
  // A TFX row was activated (A / Enter / click) or adjusted (D-pad
  // Left/Right) and its value cycled in the snapshot below. The settings
  // write itself is main.cpp's side effect: it reads ui_overlay_tfx_row()
  // and ui_overlay_tfx_values() and pushes the result through the settings
  // API, so this action is the only thing the state machine reports.
  tfx_changed = 5
};

// The TFX page's row order, in menu terms.
enum : int {
  k_tfx_row_upscale = 0,       // On / Off
  k_tfx_row_frame_gen = 1,     // Off / Auto / On
  k_tfx_row_mode = 2,          // Auto / FSR1 / Integer / RCAS
  k_tfx_row_internal_res = 3,  // 720p / 540p / 1080p
  k_tfx_row_sharpness = 4,     // 0..100, steps of 10
};

// The five TFX knobs as the state machine models them. The defaults match
// the settings.h defaults so a fresh overlay_state starts on what the
// settings hold out of the box; ui.cpp re-seeds it from the live getters
// right before every activate()/adjust() (set_tfx), so the copy never goes
// stale behind the F6/F7 hotkeys or the web dashboard. The display reads
// the trt_settings_tfx_* getters directly and never this snapshot — the
// snapshot exists to carry the cycled value from activate()/adjust() to
// main.cpp, where settings.h exposes no setter for internal res/sharpness.
struct overlay_tfx_values {
  bool upscale = false;      // matches host_settings::tfx_upscale
  int mode = 0;              // 0 auto, 1 fsr1, 2 integer, 3 rcas
  int frame_gen = 0;         // 0 off, 1 auto, 2 on
  int internal_w = 1280;     // 0x0 = native; 1280x720 = 720p
  int internal_h = 720;
  int sharpness = 80;        // 0..100 (RCAS), 80 = the settings default
};

struct overlay_state {
  static constexpr int k_root_items = 5;  // Resume, Switch Game, Steam, TFX, Home
  static constexpr int k_tfx_rows = 5;

  bool open = false;
  overlay_page page = overlay_page::root;
  int root_sel = 0;
  int game_sel = 0;
  int tfx_sel = 0;
  int game_count = 0;
  bool guest_running = false;
  overlay_tfx_values tfx;

  // The overlay may only exist over a running guest. Losing the guest
  // closes it immediately (the host lifts the input starve on the same edge).
  void set_guest_running(bool running) {
    guest_running = running;
    if (!running) close();
  }

  bool open_menu() {
    if (!guest_running || open) return false;
    open = true;
    page = overlay_page::root;
    root_sel = 0;
    tfx_sel = 0;
    return true;
  }

  // Seed the TFX snapshot from the live settings (ui.cpp reads the
  // trt_settings_tfx_* getters). Called right before activate()/adjust()
  // so the value cycled here is the value the settings actually hold.
  void set_tfx(const overlay_tfx_values& v) { tfx = v; }

  void close() {
    open = false;
    page = overlay_page::root;
  }

  bool toggle() {
    if (open) {
      close();
      return false;
    }
    return open_menu();
  }

  void set_game_count(int n) {
    game_count = n < 0 ? 0 : n;
    if (game_sel >= game_count) game_sel = game_count > 0 ? game_count - 1 : 0;
    if (game_sel < 0) game_sel = 0;
  }

  int item_count() const {
    switch (page) {
      case overlay_page::root: return k_root_items;
      case overlay_page::switch_game: return game_count;
      case overlay_page::steam: return 0;
      case overlay_page::tfx: return k_tfx_rows;
    }
    return 0;
  }

  int selected() const {
    if (page == overlay_page::switch_game) return game_sel;
    if (page == overlay_page::tfx) return tfx_sel;
    return root_sel;
  }

  void nav(int delta) {
    if (!open) return;
    const int n = item_count();
    if (n <= 0 || delta == 0) return;
    int& sel = (page == overlay_page::switch_game) ? game_sel
               : (page == overlay_page::tfx)       ? tfx_sel
                                                   : root_sel;
    sel = ((sel + delta) % n + n) % n;
  }

  // The internal render size walk: 720p -> 540p -> 1080p -> 720p, and
  // back for a negative step. A size from outside that list (native 0x0,
  // a dashboard-set 1600x900) is not on the walk: the first step enters it
  // at 720p either way, which is the size the row shows by default.
  void cycle_tfx_internal_res(int dir) {
    static const int kW[3] = {1280, 960, 1920};
    static const int kH[3] = {720, 540, 1080};
    int idx = -1;
    for (int i = 0; i < 3; ++i)
      if (tfx.internal_w == kW[i] && tfx.internal_h == kH[i]) {
        idx = i;
        break;
      }
    if (idx < 0) {
      tfx.internal_w = kW[0];
      tfx.internal_h = kH[0];
      return;
    }
    idx = ((idx + dir) % 3 + 3) % 3;
    tfx.internal_w = kW[idx];
    tfx.internal_h = kH[idx];
  }

  // Sharpness walks 0..100 in steps of 10 (11 stops) and wraps in both
  // directions, so Left/Right always has an observable effect. A value
  // that is not on a stop (a hand-edited ini) snaps to the nearest one.
  void step_tfx_sharpness(int dir) {
    int v = tfx.sharpness;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    int stop = (v + 5) / 10;  // 0..10
    stop = ((stop + dir) % 11 + 11) % 11;
    tfx.sharpness = stop * 10;
  }

  overlay_action activate() {
    if (!open) return overlay_action::none;
    switch (page) {
      case overlay_page::root:
        switch (root_sel) {
          case 0: return overlay_action::resume;
          case 1:
            page = overlay_page::switch_game;
            if (game_sel >= game_count)
              game_sel = game_count > 0 ? game_count - 1 : 0;
            return overlay_action::page_changed;
          case 2:
            page = overlay_page::steam;
            return overlay_action::page_changed;
          case 3:
            page = overlay_page::tfx;
            return overlay_action::page_changed;
          case 4: return overlay_action::go_home;
        }
        return overlay_action::none;
      case overlay_page::switch_game:
        if (game_count <= 0) return overlay_action::none;
        return overlay_action::launch_game;
      case overlay_page::steam:
        return overlay_action::none;
      case overlay_page::tfx:
        // A on a TFX row cycles that row's value in the snapshot and asks
        // the host to apply it. The value shown on screen is read from the
        // live settings by ui.cpp, never from here.
        switch (tfx_sel) {
          case k_tfx_row_upscale:
            tfx.upscale = !tfx.upscale;
            return overlay_action::tfx_changed;
          case k_tfx_row_frame_gen:
            tfx.frame_gen = ((tfx.frame_gen % 3) + 1) % 3;  // off->auto->on
            return overlay_action::tfx_changed;
          case k_tfx_row_mode:
            tfx.mode = ((tfx.mode % 4) + 1) % 4;  // auto->fsr1->integer->rcas
            return overlay_action::tfx_changed;
          case k_tfx_row_internal_res:
            cycle_tfx_internal_res(1);
            return overlay_action::tfx_changed;
          case k_tfx_row_sharpness:
            step_tfx_sharpness(1);
            return overlay_action::tfx_changed;
        }
        return overlay_action::none;
    }
    return overlay_action::none;
  }

  // D-pad Left/Right on the selected TFX row. Only the rows where a
  // direction carries meaning react: internal res steps through the size
  // walk, sharpness steps by 10. The three toggle/cycle rows answer to A
  // (and a mouse click) alone, so Left/Right is a no-op there rather than
  // a second, differently-ordered way to change the same value.
  overlay_action adjust(int delta) {
    if (!open || page != overlay_page::tfx || delta == 0)
      return overlay_action::none;
    const int dir = delta > 0 ? 1 : -1;
    switch (tfx_sel) {
      case k_tfx_row_internal_res:
        cycle_tfx_internal_res(dir);
        return overlay_action::tfx_changed;
      case k_tfx_row_sharpness:
        step_tfx_sharpness(dir);
        return overlay_action::tfx_changed;
      default:
        return overlay_action::none;
    }
  }

  // Returns true when the overlay wants to close (back pressed at the root
  // page); false when the press was consumed returning to the root page.
  bool back() {
    if (!open) return false;
    if (page != overlay_page::root) {
      page = overlay_page::root;
      return false;
    }
    return true;
  }
};

}  // namespace longan

#endif
