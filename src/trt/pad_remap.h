// tiramisu/src/trt/pad_remap.h
// Per-title controller remap profile: button map, stick swap/invert,
// trigger swap/threshold, raw-axis deadzone and sensitivity.
//
// Pure header (no engine, no settings, no WinRT) so the host settings
// layer can build a config from the per-title profile INI, the trt input
// layer can apply it at the single guest-read transform point, and the
// offline tests can exercise parse+apply without linking either.
//
// The default config is the identity: applying it returns the sample
// byte-for-byte, so a title with no remap keys behaves exactly as before.
// Remap is guest-facing only -- dashboard navigation and pad-as-mouse read
// the host pad directly and are never remapped.
#ifndef TIRAMISU_PAD_REMAP_H
#define TIRAMISU_PAD_REMAP_H

#include <cstdint>
#include <cstring>

// XINPUT_GAMEPAD_* bit positions (the layout every guest pad path uses).
// button_map[i] is the guest-visible bit mask produced when the physical
// button at bit i is held; 0 disables that button. Identity is 1u << i.
struct trt_pad_remap_cfg {
  uint16_t button_map[16];
  bool swap_sticks;     // left stick <-> right stick (guest-visible)
  bool swap_triggers;   // LT <-> RT
  bool invert_lx;       // invert applies to the guest-visible axis,
  bool invert_ly;       // i.e. after the stick swap
  bool invert_rx;
  bool invert_ry;
  int trigger_threshold;  // 0..254; 0 = off. At/below reads 0, above is
                          // rescaled so full pull still reads 255.
  int deadzone_pct;       // 0..50; 0 = off (games apply their own). Axial
                          // deadzone on the raw guest axes, rescaled.
  int sensitivity_pct;    // 10..200; 100 = identity. Scales raw axes.
};

inline trt_pad_remap_cfg trt_pad_remap_identity() {
  trt_pad_remap_cfg c{};
  for (int i = 0; i < 16; ++i) c.button_map[i] = (uint16_t)(1u << i);
  c.sensitivity_pct = 100;
  return c;
}

inline bool trt_pad_remap_is_identity(const trt_pad_remap_cfg& c) {
  for (int i = 0; i < 16; ++i)
    if (c.button_map[i] != (uint16_t)(1u << i)) return false;
  return !c.swap_sticks && !c.swap_triggers && !c.invert_lx &&
         !c.invert_ly && !c.invert_rx && !c.invert_ry &&
         c.trigger_threshold == 0 && c.deadzone_pct == 0 &&
         c.sensitivity_pct == 100;
}

namespace trt_pad_remap_detail {

// Canonical button names plus the aliases people actually type in a
// profile. Returns the bit position 0..15, -1 for "none"/"off"
// (disable), or -2 when the name is not a button at all.
inline int button_bit(const char* name, int len) {
  struct entry {
    const char* name;
    int bit;
  };
  static const entry k_names[] = {
      {"dpad_up", 0},   {"up", 0},        {"dpad_down", 1},
      {"down", 1},      {"dpad_left", 2}, {"left", 2},
      {"dpad_right", 3},{"right", 3},     {"start", 4},
      {"menu", 4},      {"back", 5},      {"view", 5},
      {"ls", 6},        {"l3", 6},        {"rs", 7},
      {"r3", 7},        {"lb", 8},        {"l1", 8},
      {"rb", 9},        {"r1", 9},        {"guide", 10},
      {"a", 12},        {"b", 13},        {"x", 14},
      {"y", 15},        {"none", -1},     {"off", -1},
  };
  for (const entry& e : k_names) {
    if ((int)std::strlen(e.name) != len) continue;
    bool same = true;
    for (int i = 0; i < len; ++i) {
      char ch = name[i];
      if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
      if (ch != e.name[i]) {
        same = false;
        break;
      }
    }
    if (same) return e.bit;
  }
  return -2;
}

inline bool is_space(char ch) { return ch == ' ' || ch == '\t'; }

}  // namespace trt_pad_remap_detail

// Parse a button-map spec such as "a=b,b=a,lb=rb,guide=none" into
// cfg.button_map (starting from identity for buttons the spec does not
// name). Pairs are comma/semicolon separated, whitespace- and
// case-tolerant; a pair with an unknown name is skipped, never fatal --
// a typo in a hand-edited profile must not break the pad. A repeated
// source button keeps the last mapping. Returns the number of pairs
// applied. Mapping is resolved from the physical state in one step, so
// "a=b,b=a" swaps instead of chaining.
inline int trt_pad_remap_parse_buttons(const char* spec,
                                       trt_pad_remap_cfg& cfg) {
  for (int i = 0; i < 16; ++i) cfg.button_map[i] = (uint16_t)(1u << i);
  if (!spec) return 0;
  int applied = 0;
  const char* p = spec;
  while (*p) {
    while (*p == ',' || *p == ';' ||
           trt_pad_remap_detail::is_space(*p))
      ++p;
    if (!*p) break;
    const char* pair_end = p;
    while (*pair_end && *pair_end != ',' && *pair_end != ';') ++pair_end;
    const char* eq = p;
    while (eq < pair_end && *eq != '=') ++eq;
    if (eq < pair_end) {
      const char* src = p;
      const char* src_end = eq;
      while (src < src_end && trt_pad_remap_detail::is_space(*src)) ++src;
      while (src_end > src &&
             trt_pad_remap_detail::is_space(src_end[-1]))
        --src_end;
      const char* dst = eq + 1;
      const char* dst_end = pair_end;
      while (dst < dst_end && trt_pad_remap_detail::is_space(*dst)) ++dst;
      while (dst_end > dst &&
             trt_pad_remap_detail::is_space(dst_end[-1]))
        --dst_end;
      const int src_bit = trt_pad_remap_detail::button_bit(
          src, (int)(src_end - src));
      const int dst_bit = trt_pad_remap_detail::button_bit(
          dst, (int)(dst_end - dst));
      // "none" is only meaningful as a target.
      if (src_bit >= 0 && dst_bit >= -1) {
        cfg.button_map[src_bit] =
            dst_bit < 0 ? (uint16_t)0 : (uint16_t)(1u << dst_bit);
        ++applied;
      }
    }
    p = pair_end;
  }
  return applied;
}

namespace trt_pad_remap_detail {

inline int clamp_axis_value(int v) {
  return v < -32768 ? -32768 : v > 32767 ? 32767 : v;
}

// Axial deadzone with rescale: inside the zone reads 0, at full
// deflection still reads full deflection.
inline int apply_deadzone(int v, int deadzone_pct) {
  if (deadzone_pct <= 0) return v;
  const int dz = deadzone_pct * 32767 / 100;
  if (v > dz) return clamp_axis_value((v - dz) * 32767 / (32767 - dz));
  if (v < -dz) return clamp_axis_value((v + dz) * 32767 / (32767 - dz));
  return 0;
}

inline int apply_sensitivity(int v, int sensitivity_pct) {
  if (sensitivity_pct == 100) return v;
  return clamp_axis_value(v * sensitivity_pct / 100);
}

inline uint8_t apply_trigger_threshold(int v, int threshold) {
  if (threshold <= 0) return (uint8_t)v;
  if (threshold > 254) threshold = 254;
  if (v <= threshold) return 0;
  return (uint8_t)((v - threshold) * 255 / (255 - threshold));
}

}  // namespace trt_pad_remap_detail

// Apply the profile to one pad sample in place. Order: buttons remap
// from the physical bits; sticks swap, then invert the guest-visible
// axis, then deadzone, then sensitivity; triggers swap, then threshold.
inline void trt_pad_remap_apply(const trt_pad_remap_cfg& cfg,
                                uint16_t* buttons, uint8_t* trigger_l,
                                uint8_t* trigger_r, int16_t* lx,
                                int16_t* ly, int16_t* rx, int16_t* ry) {
  using namespace trt_pad_remap_detail;
  uint16_t out_buttons = 0;
  for (int i = 0; i < 16; ++i)
    if (*buttons & (uint16_t)(1u << i)) out_buttons |= cfg.button_map[i];
  *buttons = out_buttons;

  int ax[4] = {*lx, *ly, *rx, *ry};
  if (cfg.swap_sticks) {
    const int tx = ax[0], ty = ax[1];
    ax[0] = ax[2];
    ax[1] = ax[3];
    ax[2] = tx;
    ax[3] = ty;
  }
  const bool invert[4] = {cfg.invert_lx, cfg.invert_ly, cfg.invert_rx,
                          cfg.invert_ry};
  for (int i = 0; i < 4; ++i) {
    if (invert[i]) ax[i] = clamp_axis_value(-ax[i]);
    ax[i] = apply_deadzone(ax[i], cfg.deadzone_pct);
    ax[i] = apply_sensitivity(ax[i], cfg.sensitivity_pct);
  }
  *lx = (int16_t)ax[0];
  *ly = (int16_t)ax[1];
  *rx = (int16_t)ax[2];
  *ry = (int16_t)ax[3];

  int tl = *trigger_l, tr = *trigger_r;
  if (cfg.swap_triggers) {
    const int t = tl;
    tl = tr;
    tr = t;
  }
  *trigger_l = apply_trigger_threshold(tl, cfg.trigger_threshold);
  *trigger_r = apply_trigger_threshold(tr, cfg.trigger_threshold);
}

#endif  // TIRAMISU_PAD_REMAP_H
