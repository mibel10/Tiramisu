// tiramisu/src/host/launch_guard.h
// Per-game logs, crash-loop (safe mode) detection, and save-restore guard.
//
// Three diagnosis/recovery pieces that share one property: they must work
// offline and be testable without the console, so this module is pure
// std::filesystem/string code with no WinRT and no UI.
//
//  * Per-game logs: every launch tees host log lines to
//    LocalState\logs\<title-slug>.log (host_log.cpp owns the FILE*), so a
//    crash bundle can name the one file that holds only that title's lines
//    instead of a global tail mixing shelf/scan/other-title noise.
//  * Crash-loop guard: the same title failing the same way twice in a row
//    offers a safe-mode retry (TFX off, mods off, default profile — the
//    settings side lives in settings.cpp). One failure is a crash; a repeat
//    of the identical fault is the signal that settings/mods may be the cause.
//  * Save restore: restoring a backup never blind-overwrites. Files that
//    would be replaced are snapshotted first, and a restore whose incoming
//    copy is older than (or disagrees with) what is on the console needs an
//    explicit confirm, with the conflict list as the prompt data.
#ifndef TIRAMISU_HOST_LAUNCH_GUARD_H
#define TIRAMISU_HOST_LAUNCH_GUARD_H

#include <cstdint>
#include <string>
#include <vector>

namespace longan {

// ---- per-game logs ---------------------------------------------------------

// Filesystem-safe, collision-resistant title slug: lowercase [a-z0-9-],
// capped, plus a short hash of the original name so "Game!" and "Game?"
// (and two titles differing only past the cap) do not share one log.
// Deterministic: the same title always maps to the same file.
std::string game_log_slug(const std::string& game);
// "logs/<slug>.log" — the LocalState-relative name crash reports quote.
std::string game_log_rel_path(const std::string& game);
// Absolute path under LocalState (native separator), empty when either
// input is empty.
std::string game_log_path(const std::string& local_state, const std::string& game);

// Per-title log cap and backups kept (<slug>.log, .log.1, .log.2).
constexpr uint64_t k_game_log_max_bytes = 2ull * 1024 * 1024;
constexpr int k_game_log_backups = 2;
// Newest title logs kept in LocalState\logs; older titles are pruned so a
// big library cannot grow the folder without bound.
constexpr int k_game_log_keep_titles = 20;

// Rotate `path` to path.1 (shifting older backups, dropping past `keep`)
// when it has reached `max_bytes`. Returns true when a rotation happened.
// A missing or small file is not an error. Caller closes any open FILE*
// on `path` first.
bool log_rotate_if_needed(const std::string& path, uint64_t max_bytes,
                          int keep = k_game_log_backups);

// Delete all but the newest `keep_titles` title logs (by mtime, backups
// go with their title). Returns the number of titles removed.
int game_logs_prune(const std::string& local_state,
                    int keep_titles = k_game_log_keep_titles);

// ---- crash-loop / safe mode -------------------------------------------------

// Consecutive identical failures of one title. `fault_key` is the stable
// identity of the fault (code, or host-fault marker) — two crashes with
// different codes are not a loop, they are two different bugs.
struct crash_streak {
  std::string game;
  std::string fault_key;
  int count = 0;              // consecutive identical failures, >=1 after a failure
  bool safe_mode_tried = false;  // a safe-mode launch is part of this streak
};

struct crash_loop_decision {
  crash_streak streak;
  // Offer "Safe retry" on the failure card: the identical fault repeated.
  bool offer_safe_mode = false;
};

// Stable fault identity for a failure record. A nonzero code keys on the
// code; a codeless host fault keys on the host-fault marker so repeated
// host deaths of the same title still count as a loop.
std::string crash_fault_key(uint32_t code, bool host_fault);

// Fold one failure into the streak. Same title (case-insensitive) + same
// fault extends it; anything else starts a new streak at 1. A clean run
// resets by simply not calling this and clearing the streak (main.cpp).
crash_loop_decision crash_loop_on_failure(const crash_streak& prev,
                                          const std::string& game,
                                          uint32_t code, bool host_fault,
                                          bool was_safe_mode);

// ---- save-restore guard ------------------------------------------------------

// One file in a restore, as seen on either side. `rel` uses '/' and is
// relative to LocalState (e.g. "drive_c/Users/Player/.../save.dat").
struct save_file_state {
  std::string rel;
  uint64_t size = 0;
  int64_t mtime = 0;  // unix seconds; 0 = unknown
  bool exists = false;
};

enum class save_conflict_kind {
  new_file,               // nothing on the console to lose
  identical,              // same size and mtime: extracting changes nothing
  overwrite_newer,        // incoming is newer: the expected restore direction
  conflict_existing_newer,// console copy is newer: restoring would go backwards
  conflict_disagrees,     // same/unknown mtime, different size
};

struct save_restore_entry {
  save_file_state existing;
  save_file_state incoming;
  save_conflict_kind kind = save_conflict_kind::new_file;
};

struct save_restore_plan {
  std::vector<save_restore_entry> entries;
  int new_files = 0;
  int identical = 0;
  int overwrites = 0;   // existing files that would be replaced (snapshot set)
  int conflicts = 0;    // overwrites that need an explicit confirm first
  bool needs_confirm() const { return conflicts > 0; }
  // Rel paths of existing files the restore would replace — exactly the
  // set the pre-restore snapshot must capture.
  std::vector<std::string> overwrite_paths() const;
};

// A rel path safe to join under LocalState: no absolute/drive form, no
// ".." component, no backslash, non-empty. (webxfer sanitizes too; the
// guard re-checks because it writes snapshot copies from these names.)
bool save_rel_path_safe(const std::string& rel);

save_conflict_kind save_classify(const save_file_state& existing,
                                 const save_file_state& incoming);

// Match incoming files against what is on the console (rel match is
// case-insensitive: the console filesystem is). Unsafe rel paths are
// dropped from the plan entirely — they are never extracted or snapshotted.
save_restore_plan save_restore_plan_build(
    const std::vector<save_file_state>& existing,
    const std::vector<save_file_state>& incoming);

// Prompt data for the web UI: counts plus the conflict list (capped, with
// the true total in "conflicts"). `snapshot_dir` is the pre-restore
// snapshot that will be / was taken, empty when none.
std::string save_restore_plan_json(const save_restore_plan& plan,
                                   const std::string& snapshot_dir = std::string());

// Copy each root/<rel> into root/save-snapshots/<stamp>/<rel> with a
// manifest.txt (rel, size). All-or-nothing: any failure removes
// the partial snapshot and returns empty, so the caller can abort the
// restore instead of overwriting without a way back. `stamp` must be
// [0-9A-Za-z-]{1,64} (caller supplies a timestamp). Existing snapshots
// are pruned to the newest `keep` (stamp order) after a successful one.
std::string save_snapshot_create(const std::string& root,
                                 const std::vector<std::string>& rel_paths,
                                 const std::string& stamp, int keep = 3);

}  // namespace longan

#endif
