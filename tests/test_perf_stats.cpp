// Offline checks for the perf frame meter + dynamic resolution scaler
// (src/host/perf_stats.h): FPS/1%low math and the scaler's hysteresis.
#include "../src/host/perf_stats.h"

#include <cmath>
#include <cstdio>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg)                                        \
  do {                                                          \
    if (cond) {                                                 \
      ++g_pass;                                                 \
      printf("  ok: %s\n", (msg));                              \
    } else {                                                    \
      ++g_fail;                                                 \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__);        \
    }                                                           \
  } while (0)

static bool near(double a, double b, double eps) { return std::fabs(a - b) <= eps; }

int main() {
  printf("=== perf frame meter + dynamic resolution scaler ===\n");

  // Steady 16 ms frames: fps and 1% low both ~62.5.
  {
    longan::perf_frame_meter m;
    uint64_t t = 1000;
    m.record(t);
    for (int i = 0; i < 200; ++i) {
      t += 16;
      m.record(t);
    }
    const auto s = m.snapshot(t);
    CHECK(near(s.frame_ms, 16.0, 0.6), "steady 16ms frames average 16ms");
    CHECK(near(s.fps, 62.5, 2.5), "steady 16ms frames report ~62 fps");
    CHECK(near(s.low1_fps, 62.5, 2.5), "steady stream 1% low matches fps");
    CHECK(s.worst_ms <= 16.5, "steady stream worst frame is one interval");
    CHECK(m.ema_ms() > 15.0 && m.ema_ms() < 17.0, "ema converges to the interval");
  }

  // One 100 ms spike in 100 frames: worst 1% is that spike alone.
  {
    longan::perf_frame_meter m;
    uint64_t t = 0;
    m.record(t);
    for (int i = 0; i < 99; ++i) {
      t += 16;
      m.record(t);
    }
    t += 100;
    m.record(t);
    const auto s = m.snapshot(t);
    CHECK(near(s.worst_ms, 100.0, 0.5), "spike is the worst frame");
    CHECK(near(s.low1_fps, 10.0, 0.6), "1% low is the spike rate");
    CHECK(s.fps > 50.0, "average fps stays high despite one spike");
  }

  // Empty meter snapshots to zeros, not garbage.
  {
    longan::perf_frame_meter m;
    const auto s = m.snapshot(5000);
    CHECK(s.fps == 0.0 && s.low1_fps == 0.0 && s.frames == 0, "empty meter is zeros");
  }

  // Scaler at a 30 fps budget (33.3 ms): warm-up blocks the first 3 s,
  // then over-budget steps down 10 points per second to the 35 floor,
  // and recovers slowly (+2 after 10 s of headroom).
  {
    longan::dynamic_resolution_scaler sc;
    sc.reset(67, 0);
    CHECK(sc.effective_scale() == 67 && !sc.active(), "scaler starts at user scale");
    CHECK(!sc.update(40.0, 33.333, 1000), "warm-up blocks steps in the first 3s");
    CHECK(!sc.update(40.0, 33.333, 2999), "warm-up still active just before 3s");
    CHECK(sc.update(40.0, 33.333, 3000) && sc.current_scale() == 57,
          "over budget steps down 10 after warm-up");
    CHECK(!sc.update(40.0, 33.333, 3500), "1s cooldown blocks rapid steps");
    CHECK(sc.update(40.0, 33.333, 4000) && sc.current_scale() == 47, "second step down");
    CHECK(sc.update(40.0, 33.333, 5000) && sc.current_scale() == 37, "third step down");
    CHECK(sc.update(40.0, 33.333, 6000) && sc.current_scale() == 35, "scale floors at 35");
    CHECK(!sc.update(40.0, 33.333, 7000) && sc.current_scale() == 35,
          "floor holds while over budget");
    CHECK(sc.active(), "scaler reports active below user scale");
    // Recovery needs 10 s since the last change (at 6000) plus headroom.
    CHECK(!sc.update(10.0, 33.333, 10000), "recovery waits out its 10s cooldown");
    CHECK(sc.update(10.0, 33.333, 16000) && sc.current_scale() == 37,
          "headroom steps back up by 2");
    // In-budget ema (33.3ms at cap 30) neither steps down nor up.
    longan::dynamic_resolution_scaler sc2;
    sc2.reset(67, 0);
    CHECK(!sc2.update(33.4, 33.333, 100000) && sc2.effective_scale() == 67,
          "at-budget frames hold the user scale");
  }

  printf("result: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
