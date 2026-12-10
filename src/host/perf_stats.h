#pragma once
// Rolling frame-time meter + dynamic resolution scaler (header-only, like
// dashboard_presentation.h, so the offline gate can test the arithmetic
// without a console).
//
// The meter keeps the last 1024 present intervals and reports average FPS
// plus the 1% low (FPS computed from the mean of the worst 1% of frame
// times). The scaler compares an EMA of frame time against the frame
// budget implied by the frame-rate cap: sustained over-budget steps the
// effective render scale down (10 points, floor 35) after a 3 s warm-up
// and 1 s cooldown, sustained headroom steps it back up toward the user's
// scale (+2, 10 s cooldown). Hysteresis keeps resolution from oscillating.
#include <algorithm>
#include <array>
#include <cstdint>

namespace longan {

struct perf_frame_sample {
  double fps = 0.0;
  double frame_ms = 0.0;
  double low1_fps = 0.0;
  double worst_ms = 0.0;
  unsigned frames = 0;
};

class perf_frame_meter {
 public:
  void reset() {
    intervals_.fill(0.0f);
    head_ = 0;
    count_ = 0;
    started_ = false;
    ema_ms_ = 0.0;
    cache_valid_ = false;
  }

  void record(uint64_t now_ms) {
    if (!started_) {
      started_ = true;
      last_ms_ = now_ms;
      return;
    }
    uint64_t dt = now_ms - last_ms_;
    last_ms_ = now_ms;
    if (dt == 0) return;
    if (dt > 1000) dt = 1000;  // suspend/hitch clamp: one hole must not poison the window
    const float ms = static_cast<float>(dt);
    intervals_[head_] = ms;
    head_ = (head_ + 1) % k_ring;
    if (count_ < k_ring) ++count_;
    ema_ms_ = ema_ms_ == 0.0 ? ms : ema_ms_ * 0.95 + ms * 0.05;
  }

  double ema_ms() const { return ema_ms_; }
  unsigned frames() const { return count_; }

  // Snapshot is cached for 250 ms: the sort below runs at most 4x/s no
  // matter how often the overlay draws.
  perf_frame_sample snapshot(uint64_t now_ms) {
    if (cache_valid_ && now_ms - cache_ms_ < 250) return cache_;
    perf_frame_sample s{};
    if (count_ > 0) {
      std::array<float, k_ring> sorted{};
      for (unsigned i = 0; i < count_; ++i) sorted[i] = intervals_[i];
      std::sort(sorted.begin(), sorted.begin() + count_);
      double sum = 0.0;
      for (unsigned i = 0; i < count_; ++i) sum += sorted[i];
      s.frame_ms = sum / count_;
      s.fps = s.frame_ms > 0.0 ? 1000.0 / s.frame_ms : 0.0;
      s.worst_ms = sorted[count_ - 1];
      const unsigned worst_n = count_ / 100 > 0 ? count_ / 100 : 1;
      double wsum = 0.0;
      for (unsigned i = count_ - worst_n; i < count_; ++i) wsum += sorted[i];
      const double worst_avg = wsum / worst_n;
      s.low1_fps = worst_avg > 0.0 ? 1000.0 / worst_avg : 0.0;
      s.frames = count_;
    }
    cache_ = s;
    cache_ms_ = now_ms;
    cache_valid_ = true;
    return s;
  }

 private:
  static constexpr unsigned k_ring = 1024;
  std::array<float, k_ring> intervals_{};
  unsigned head_ = 0;
  unsigned count_ = 0;
  uint64_t last_ms_ = 0;
  bool started_ = false;
  double ema_ms_ = 0.0;
  perf_frame_sample cache_{};
  uint64_t cache_ms_ = 0;
  bool cache_valid_ = false;
};

class dynamic_resolution_scaler {
 public:
  void reset(int user_scale, uint64_t now_ms) {
    user_scale_ = user_scale < 50 ? 50 : (user_scale > 200 ? 200 : user_scale);
    current_ = user_scale_;
    birth_ms_ = now_ms;
    last_change_ms_ = now_ms;
  }

  int user_scale() const { return user_scale_; }
  int current_scale() const { return current_; }
  int effective_scale() const { return current_ < user_scale_ ? current_ : user_scale_; }
  bool active() const { return current_ < user_scale_; }

  // Returns true when the scale changed. budget_ms is the target frame
  // time (1000/cap); ema_ms is the rolling frame-time average. The first
  // 3 s after reset are a warm-up (loading screens and shader compiles
  // would otherwise tank the scale before gameplay starts).
  bool update(double ema_ms, double budget_ms, uint64_t now_ms) {
    if (budget_ms <= 0.0 || ema_ms <= 0.0) return false;
    if (now_ms - birth_ms_ < 3000) return false;
    if (ema_ms > budget_ms * 1.15 && current_ > k_floor &&
        now_ms - last_change_ms_ >= 1000) {
      current_ = current_ - 10 < k_floor ? k_floor : current_ - 10;
      last_change_ms_ = now_ms;
      return true;
    }
    if (ema_ms < budget_ms * 0.70 && current_ < user_scale_ &&
        now_ms - last_change_ms_ >= 10000) {
      current_ = current_ + 2 > user_scale_ ? user_scale_ : current_ + 2;
      last_change_ms_ = now_ms;
      return true;
    }
    return false;
  }

 private:
  static constexpr int k_floor = 35;
  int user_scale_ = 100;
  int current_ = 100;
  uint64_t birth_ms_ = 0;
  uint64_t last_change_ms_ = 0;
};

}  // namespace longan
