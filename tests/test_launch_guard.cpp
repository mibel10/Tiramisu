// tiramisu/tests/test_launch_guard.cpp
// Offline checks for per-game logs, the crash-loop/safe-mode guard, and the
// save-restore snapshot/conflict path (launch_guard), plus the failure
// record fields and settings override they drive.
#include "../src/host/launch_guard.h"
#include "../src/host/launch_failure.h"
#include "../src/host/settings.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace longan;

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

static void write_file(const fs::path& p, const std::string& data) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << data;
}

static std::string read_file(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

int main() {
  const fs::path root = fs::temp_directory_path() / "tiramisu-launch-guard-test";
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root);
  const std::string ls = root.string();

  // --- per-game log routing ---------------------------------------------
  CHECK(game_log_slug("Celeste") == game_log_slug("Celeste"),
        "slug is deterministic");
  CHECK(game_log_slug("Celeste") != game_log_slug("Cuphead"),
        "different titles get different logs");
  CHECK(game_log_slug("Game!") != game_log_slug("Game?"),
        "titles differing only in punctuation do not share a log");
  CHECK(game_log_slug("../../etc/passwd").find('/') == std::string::npos &&
            game_log_slug("../../etc/passwd").find("..") == std::string::npos,
        "slug cannot escape the logs directory");
  CHECK(!game_log_slug("").empty() && game_log_rel_path("").empty(),
        "empty title has no per-game log");
  CHECK(contains(game_log_rel_path("Celeste"), "logs/celeste-") &&
            contains(game_log_rel_path("Celeste"), ".log"),
        "rel path names logs/<slug>.log for crash reports");
  const std::string celeste_log = game_log_path(ls, "Celeste");
  CHECK(contains(celeste_log, "logs") && contains(celeste_log, "celeste-"),
        "absolute path is title-scoped under LocalState/logs");

  // --- rotation -----------------------------------------------------------
  write_file(celeste_log, std::string(100, 'a'));
  CHECK(!log_rotate_if_needed(celeste_log, 200), "small log does not rotate");
  CHECK(log_rotate_if_needed(celeste_log, 50), "log at cap rotates");
  CHECK(!fs::exists(celeste_log) && read_file(celeste_log + ".1").size() == 100,
        "rotated log lands in .1");
  write_file(celeste_log, std::string(60, 'b'));
  CHECK(log_rotate_if_needed(celeste_log, 50), "second rotation happens");
  CHECK(read_file(celeste_log + ".1").size() == 60 &&
            read_file(celeste_log + ".2").size() == 100,
        "backups shift .1 -> .2");
  write_file(celeste_log, std::string(70, 'c'));
  log_rotate_if_needed(celeste_log, 50);
  CHECK(read_file(celeste_log + ".2").size() == 60 &&
            !fs::exists(celeste_log + ".3"),
        "oldest backup is dropped past the keep count");
  CHECK(!log_rotate_if_needed(ls + "/logs/missing.log", 1),
        "missing log rotation is a no-op");

  // --- prune to newest titles ----------------------------------------------
  for (int i = 0; i < 5; ++i) {
    const std::string p = game_log_path(ls, "Title " + std::to_string(i));
    write_file(p, "x");
    write_file(p + ".1", "y");
    // Stagger mtimes so "newest" is unambiguous.
    fs::last_write_time(p, fs::file_time_type{} +
                               std::chrono::seconds(1000 + i * 10), ec);
  }
  const int pruned = game_logs_prune(ls, 2);
  CHECK(pruned >= 3, "prune removes older title logs");
  CHECK(fs::exists(game_log_path(ls, "Title 4")) &&
            fs::exists(game_log_path(ls, "Title 3")),
        "newest title logs survive pruning");
  CHECK(!fs::exists(game_log_path(ls, "Title 0")) &&
            !fs::exists(game_log_path(ls, "Title 0") + ".1"),
        "pruned title loses its backups too");

  // --- crash-loop detection --------------------------------------------------
  crash_streak none;
  auto d1 = crash_loop_on_failure(none, "Celeste", 127, false, false);
  CHECK(d1.streak.count == 1 && !d1.offer_safe_mode,
        "first failure is a crash, not a loop");
  auto d2 = crash_loop_on_failure(d1.streak, "celeste", 127, false, false);
  CHECK(d2.streak.count == 2 && d2.offer_safe_mode,
        "identical repeat offers safe mode (title match is case-insensitive)");
  auto d3 = crash_loop_on_failure(d2.streak, "Celeste", 0xC0000005, false, false);
  CHECK(d3.streak.count == 1 && !d3.offer_safe_mode,
        "a different fault starts a new streak");
  auto d4 = crash_loop_on_failure(d2.streak, "Cuphead", 127, false, false);
  CHECK(d4.streak.count == 1 && !d4.offer_safe_mode,
        "a different title starts a new streak");
  auto h1 = crash_loop_on_failure(none, "Celeste", 0, true, false);
  auto h2 = crash_loop_on_failure(h1.streak, "Celeste", 0, true, true);
  CHECK(h2.offer_safe_mode && h2.streak.safe_mode_tried,
        "repeated codeless host faults loop, and safe-mode use is remembered");
  auto hd = crash_loop_on_failure(d2.streak, "Celeste", 0, true, false);
  CHECK(hd.streak.count == 3 && hd.offer_safe_mode,
        "a host death extends the same title's streak");
  auto s1 = crash_loop_on_failure(d2.streak, "Celeste", 127, false, true);
  CHECK(s1.streak.count == 3 && s1.streak.safe_mode_tried && s1.offer_safe_mode,
        "safe-mode failure extends the streak and keeps the offer");

  // --- failure record carries the guard state --------------------------------
  launch_failure f;
  f.game = "Celeste";
  f.code = 127;
  f.detail = "guest ExitProcess(127)";
  f.streak_count = 2;
  f.safe_mode_offered = true;
  f.game_log = game_log_rel_path("Celeste");
  CHECK(contains(launch_failure_advice(f), "safe mode") &&
            contains(launch_failure_advice(f), "TFX and mods off"),
        "card advice names the safe-mode retry and what it turns off");
  launch_failure used = f;
  used.safe_mode_used = true;
  CHECK(contains(launch_failure_advice(used), "Safe mode didn't fix"),
        "advice is honest when safe mode already failed");
  CHECK(launch_failure_store(ls, launch_failure_state::failed, f),
        "failure record stores");
  launch_failure_state state = launch_failure_state::none;
  launch_failure back;
  CHECK(launch_failure_load(ls, &state, &back) &&
            back.streak_count == 2 && back.safe_mode_offered &&
            !back.safe_mode_used && back.game_log == f.game_log,
        "streak/safe-offer/game-log round-trip through the record");

  // --- settings safe-mode override ---------------------------------------------
  {
    host_settings base;
    base.tfx_upscale = true;
    base.tfx_frame_gen = "on";
    base.mods_enabled = true;
    base.mod_profile = "fancy";
    base.default_input = "kbm";
    base.resolution_scale = 150;
    settings_store(base, ls);
    settings_set_safe_mode(true);
    const host_settings safe = settings_get();
    CHECK(!safe.tfx_upscale && safe.tfx_frame_gen == "off",
          "safe mode turns TFX and frame generation off");
    CHECK(!safe.mods_enabled && safe.mod_profile.empty(),
          "safe mode turns mods off");
    CHECK(safe.default_input == "auto" && safe.resolution_scale == 100,
          "safe mode restores default input and resolution");
    CHECK(settings_safe_mode(), "safe mode reports itself active");
    settings_clear_profile();
    const host_settings after = settings_get();
    CHECK(!settings_safe_mode() && after.tfx_upscale && after.mods_enabled,
          "clearing the profile ends safe mode and restores user settings");
  }

  // --- save conflict classification --------------------------------------------
  save_file_state ex{"drive_c/save.dat", 100, 1000, true};
  save_file_state newer{"drive_c/save.dat", 120, 2000, true};
  save_file_state older{"drive_c/save.dat", 90, 500, true};
  save_file_state same{"drive_c/save.dat", 100, 1000, true};
  save_file_state missing{"drive_c/save.dat", 0, 0, false};
  CHECK(save_classify(missing, newer) == save_conflict_kind::new_file,
        "no console copy is a new file");
  CHECK(save_classify(ex, same) == save_conflict_kind::identical,
        "same size and mtime is identical");
  CHECK(save_classify(ex, newer) == save_conflict_kind::overwrite_newer,
        "newer incoming is the expected restore direction");
  CHECK(save_classify(ex, older) ==
            save_conflict_kind::conflict_existing_newer,
        "older incoming would overwrite a newer console save: conflict");
  save_file_state disagree{"drive_c/save.dat", 101, 1000, true};
  CHECK(save_classify(ex, disagree) == save_conflict_kind::conflict_disagrees,
        "same mtime, different size disagrees: conflict");
  save_file_state dos_time{"drive_c/save.dat", 100, 999, true};
  CHECK(save_classify(ex, dos_time) == save_conflict_kind::identical,
        "zip DOS-time rounding does not make a backup conflict with itself");
  save_file_state unknown_time{"drive_c/save.dat", 100, 0, true};
  CHECK(save_classify(ex, unknown_time) ==
            save_conflict_kind::conflict_disagrees,
        "unknown mtime never proves identical, even at equal size");

  CHECK(save_rel_path_safe("drive_c/Users/Player/save.dat"),
        "ordinary save path is safe");
  CHECK(!save_rel_path_safe("../settings.ini") &&
            !save_rel_path_safe("drive_c/../../x") &&
            !save_rel_path_safe("/etc/passwd") &&
            !save_rel_path_safe("drive_c\\save.dat") &&
            !save_rel_path_safe("C:/save.dat") && !save_rel_path_safe(""),
        "traversal/absolute/backslash/drive paths are refused");

  const std::vector<save_file_state> existing = {
      {"drive_c/a.dat", 100, 1000, true},
      {"drive_c/b.dat", 100, 1000, true},
      {"profiles/celeste.ini", 50, 1000, true},
  };
  const std::vector<save_file_state> incoming = {
      {"drive_c/A.DAT", 120, 2000, true},       // newer overwrite (case match)
      {"drive_c/b.dat", 90, 500, true},         // conflict: existing newer
      {"drive_c/new.dat", 10, 2000, true},      // new
      {"../evil.dat", 10, 2000, true},          // dropped
  };
  const save_restore_plan plan = save_restore_plan_build(existing, incoming);
  CHECK(plan.entries.size() == 3, "unsafe incoming path is dropped from plan");
  CHECK(plan.new_files == 1 && plan.overwrites == 2 && plan.conflicts == 1 &&
            plan.needs_confirm(),
        "plan counts new/overwrite/conflict and needs confirm");
  CHECK(plan.overwrite_paths().size() == 2,
        "snapshot set is exactly the files that would be replaced");
  const std::string json = save_restore_plan_json(plan);
  CHECK(contains(json, "\"needs_confirm\":true") &&
            contains(json, "drive_c/b.dat") &&
            contains(json, "existing_newer"),
        "conflict prompt JSON carries the file and the reason");

  const save_restore_plan clean = save_restore_plan_build(
      existing, {{"drive_c/a.dat", 120, 2000, true}});
  CHECK(!clean.needs_confirm() && clean.overwrites == 1,
        "newer-only restore needs no confirm but still snapshots");

  // --- pre-restore snapshot -----------------------------------------------------
  write_file(root / "drive_c/a.dat", "console-a");
  write_file(root / "drive_c/b.dat", "console-b");
  const std::string snap = save_snapshot_create(
      ls, {"drive_c/a.dat", "drive_c/b.dat"}, "20261222-014800");
  CHECK(!snap.empty() &&
            read_file(fs::path(snap) / "drive_c/a.dat") == "console-a" &&
            read_file(fs::path(snap) / "drive_c/b.dat") == "console-b",
        "snapshot copies the files a restore would replace");
  CHECK(contains(read_file(fs::path(snap) / "manifest.txt"), "drive_c/a.dat"),
        "snapshot manifest names its files");
  CHECK(save_snapshot_create(ls, {"drive_c/a.dat"}, "20261222-014800").empty(),
        "snapshot never merges into an existing stamp");
  CHECK(save_snapshot_create(ls, {"drive_c/missing.dat"}, "20261222-015000")
                .empty() &&
            !fs::exists(root / "save-snapshots/20261222-015000"),
        "failed snapshot leaves no partial directory posing as a way back");
  CHECK(save_snapshot_create(ls, {"../x"}, "20261222-015100").empty(),
        "snapshot refuses traversal paths");
  // Prune: newest 3 stamps survive.
  save_snapshot_create(ls, {"drive_c/a.dat"}, "20261222-020000");
  save_snapshot_create(ls, {"drive_c/a.dat"}, "20261222-030000");
  save_snapshot_create(ls, {"drive_c/a.dat"}, "20261222-040000");
  CHECK(!fs::exists(root / "save-snapshots/20261222-014800") &&
            fs::exists(root / "save-snapshots/20261222-040000"),
        "snapshots prune to the newest three");

  fs::remove_all(root, ec);
  printf("%d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
