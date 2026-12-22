#pragma once

#include "game_library.h"
#include "launch_verdict.h"

#include <future>
#include <string>

namespace longan {

// UI-thread presenter for game and USB catalog changes. Mod discovery is the
// one disk-reading operation here and has a single worker at a time.
class dashboard_shelf {
  struct badge_result {
    uint64_t request;
    std::wstring text;
  };
  uint64_t games_revision_ = UINT64_MAX, volume_revision_ = UINT64_MAX;
  int selected_ = -1;
  bool inspector_open_ = false;
  uint64_t badge_request_ = 0, next_badge_ms_ = 0;
  std::future<badge_result> badge_job_;

  // Will-it-boot badge for the selected game. The verdict is read once per
  // selection (never per frame) and kept until the selection moves. The
  // library scan's verdict scan stores it before first launch; when no
  // verdict is stored (unscannable title) the badge says Not checked yet.
  std::string verdict_dir_;
  launch_verdict verdict_;

  void refresh_usb();
  void refresh_badge(const std::string& state_dir, const game_entry& game,
                     uint64_t now_ms, bool changed, bool dirty);
  void refresh_verdict(const std::vector<game_entry>& games, int selected,
                       const std::string& state_dir, bool force,
                       uint64_t now_ms);
  void publish_verdict(const launch_verdict& verdict,
                       const launch_verdict_history& history);
  // This game's own crash/clean history (see launch_verdict_history).
  launch_verdict_history verdict_history(const std::vector<game_entry>& games,
                                         int selected,
                                         const std::string& state_dir);

 public:
  void update(const std::vector<game_entry>& games, uint64_t games_revision, int selected,
              const std::string& state_dir, bool show_inspector, bool badge_dirty, uint64_t now_ms);
};

} // namespace longan
